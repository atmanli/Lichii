// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/frontend/emulated_console.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/six_axis/six_axis.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Service::HID;
using Core::HID::NpadIdType;
using Core::HID::NpadStyleIndex;

constexpr char Engine[] = "six_axis_rest_test";

// Mapped motion devices that report only when the test triggers them, as a key motion does
// before its first press, by motion slot. A Pro Controller's samples come from the first slot.
std::array<Common::Input::InputDevice*, Settings::NativeMotion::NumMotions> motions{};
int motions_created{};

struct InputFactory final : Common::Input::Factory<Common::Input::InputDevice> {
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        auto device = std::make_unique<Common::Input::InputDevice>();
        motions.at(static_cast<std::size_t>(params.Get("slot", 0))) = device.get();
        ++motions_created;
        return device;
    }
};

// The virtual motion (Android's phone sensor): player 1's two motion devices, newest last, and
// the console's.
std::vector<Common::Input::InputDevice*> player1_virtual_motions;
Common::Input::InputDevice* console_virtual_motion{};

struct VirtualFactory final : Common::Input::Factory<Common::Input::InputDevice> {
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        auto device = std::make_unique<Common::Input::InputDevice>();
        if (params.Has("motion")) {
            if (params.Get("port", -1) == 0) {
                player1_virtual_motions.push_back(device.get());
            } else if (params.Get("port", -1) == 8) {
                console_virtual_motion = device.get();
            }
        }
        return device;
    }
};

// Registers the virtual motion's engine for one test.
struct VirtualMotion {
    VirtualMotion() {
        Common::Input::RegisterInputFactory("virtual_gamepad", std::make_shared<VirtualFactory>());
    }
    ~VirtualMotion() {
        Common::Input::UnregisterInputFactory("virtual_gamepad");
        player1_virtual_motions.clear();
        console_virtual_motion = nullptr;
    }
};

const std::string TestMotion = fmt::format("engine:{}", Engine);

// Maps player 1's motions to `motion` (empty: no motion device), one device per slot.
void MapMotions(const std::string& motion) {
    auto& player = Settings::values.players.GetValue()[0];
    for (std::size_t slot = 0; slot < player.motions.size(); ++slot) {
        player.motions[slot] = motion.empty() ? motion : fmt::format("{},slot:{}", motion, slot);
    }
}

// A motion device's sample: a tilted pad turning about y.
Common::Input::CallbackStatus TiltedSample() {
    Common::Input::CallbackStatus sample{.type = Common::Input::InputType::Motion};
    sample.motion_status.accel.x.raw_value = 0.6f;
    sample.motion_status.accel.z.raw_value = -0.8f;
    sample.motion_status.gyro.y.raw_value = 0.5f;
    sample.motion_status.delta_timestamp = 5000;
    return sample;
}

// A still pad's sample with a little gyro drift, which the motion input learns as its bias.
Common::Input::CallbackStatus StillSample() {
    Common::Input::CallbackStatus sample{.type = Common::Input::InputType::Motion};
    sample.motion_status.accel.z.raw_value = -1.0f;
    sample.motion_status.gyro.x.raw_value = 0.002f;
    sample.motion_status.delta_timestamp = 5000;
    return sample;
}

// Player 1 as a Pro Controller, with its motions mapped to `motion` (empty: no motion device),
// a SixAxis resource on one applet, and the shared memory it writes.
struct SixAxisHarness {
    explicit SixAxisHarness(const std::string& motion)
        : saved_player{Settings::values.players.GetValue()[0]},
          saved_motion_enabled{Settings::values.motion_enabled.GetValue()} {
        Common::Input::RegisterInputFactory(Engine, std::make_shared<InputFactory>());
        Settings::values.motion_enabled.SetValue(true);
        auto& player = Settings::values.players.GetValue()[0];
        player.connected = true;
        player.controller_type = Settings::ControllerType::ProController;
        MapMotions(motion);
    }
    ~SixAxisHarness() {
        Settings::values.players.GetValue()[0] = saved_player;
        Settings::values.motion_enabled.SetValue(saved_motion_enabled);
        Common::Input::UnregisterInputFactory(Engine);
        motions = {};
    }

    Settings::PlayerInput saved_player;
    bool saved_motion_enabled;
};

void CheckAccelGyro(const Common::Vec<f32, 3>& accel, const Common::Vec<f32, 3>& gyro) {
    CHECK(accel[0] == 0.0f);
    CHECK(accel[1] == 0.0f);
    CHECK(accel[2] == -1.0f);
    CHECK(gyro[0] == 0.0f);
    CHECK(gyro[1] == 0.0f);
    CHECK(gyro[2] == 0.0f);
}

void CheckTilted(const Common::Vec<f32, 3>& accel, const Common::Vec<f32, 3>& gyro) {
    CHECK(accel[0] == 0.6f);
    CHECK(accel[1] == 0.0f);
    CHECK(accel[2] == -0.8f);
    CHECK(gyro[1] == 0.5f);
}

void CheckAtRest(const Core::HID::SixAxisSensorState& state) {
    CHECK(state.attribute.is_connected == 1);
    CheckAccelGyro(state.accel, state.gyro);
    for (std::size_t row = 0; row < 3; ++row) {
        for (std::size_t column = 0; column < 3; ++column) {
            CHECK(state.orientation[row][column] == (row == column ? 1.0f : 0.0f));
        }
    }
}

// Runs one six-axis update for player 1 and returns its newest Fullkey sample; `at_rest` gets
// what IsSixAxisSensorAtRest reports. `before_update` runs on the controller once it is
// connected.
template <typename BeforeUpdate>
Core::HID::SixAxisSensorState SampleOnce(bool& at_rest, BeforeUpdate&& before_update) {
    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 aruid = 1;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "six-axis-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    auto npad = std::make_shared<NPad>(system.HIDCore(), service_context);
    npad->SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                           nullptr, nullptr, nullptr);
    REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
    applet_resource->EnableSixAxisSensor(aruid, true);
    SixAxis six_axis{system.HIDCore(), npad};
    six_axis.SetAppletResource(applet_resource, &shared_mutex);
    REQUIRE(six_axis.Activate().IsSuccess());

    auto* controller = system.HIDCore().GetEmulatedController(player);
    controller->ReloadFromSettings();
    controller->EnableConfiguration();
    controller->SetNpadStyleIndex(NpadStyleIndex::Fullkey);
    controller->Connect(true);
    controller->DisableConfiguration();
    REQUIRE(controller->IsConnected());
    before_update(*controller);

    six_axis.OnUpdate(system.CoreTiming());

    const Core::HID::SixAxisSensorHandle handle{
        .npad_type = NpadStyleIndex::Fullkey,
        .npad_id = static_cast<u8>(player),
        .device_index = Core::HID::DeviceIndex::None,
    };
    REQUIRE(six_axis.IsSixAxisSensorAtRest(handle, at_rest).IsSuccess());

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    const auto& entry = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)];
    return entry.internal_state.sixaxis_fullkey_lifo.lifo.ReadCurrentEntry().state;
}

} // Anonymous namespace

TEST_CASE("A pad without a motion device reports six-axis at rest", "[hid][six_axis]") {
    SixAxisHarness harness{""};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) {});
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A mapped motion that hasn't reported yet reports six-axis at rest", "[hid][six_axis]") {
    // A key motion: its device exists, and reports only once its key is first pressed.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) { REQUIRE(motions[0] != nullptr); });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A key motion's released key reports the same rest state", "[hid][six_axis]") {
    // What input_converter makes of a released key motion: gravity on -z, nothing else.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(motions[0] != nullptr);
        Common::Input::CallbackStatus released{.type = Common::Input::InputType::Button};
        released.button_status.value = false;
        motions[0]->TriggerOnChange(released);
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A motion device's sample replaces the rest state", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
    });
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A motion device kept across a reload keeps its last sample", "[hid][six_axis]") {
    // Closing the controller settings mid-game reloads every device, the same ones included.
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        controller.ReloadFromSettings();
    });
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A new gyro threshold keeps the device's sample and gyro bias", "[hid][six_axis]") {
    // Set gyro threshold sends the same device again with one parameter changed.
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    Common::Vec<f32, 3> bias_before{};
    Common::Vec<f32, 3> bias_after{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        motions[0]->TriggerOnChange(TiltedSample());
        bias_before = controller.GetMotionValues()[0].emulated.GetGyroBias();
        auto param = controller.GetMotionParam(0);
        param.Set("threshold", 0.01f);
        const int created_before = motions_created;
        controller.SetMotionParam(0, param);
        // The device was made again from the new parameters.
        CHECK(motions_created > created_before);
        CHECK(controller.GetMotionParam(0).Get("threshold", 0.0f) == 0.01f);
        bias_after = controller.GetMotionValues()[0].emulated.GetGyroBias();
    });
    CHECK(bias_before[0] > 0.0f);
    CHECK(bias_after[0] == bias_before[0]);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A slot the virtual motion feeds keeps its sample and bias across a reload",
          "[hid][six_axis]") {
    // On Android the phone sensor feeds player 1 through the virtual motion, its own motions
    // mapped to nothing. Closing the settings in game reloads the controller.
    SixAxisHarness harness{""};
    VirtualMotion virtual_motion;
    bool at_rest{true};
    Common::Vec<f32, 3> bias_before{};
    Common::Vec<f32, 3> bias_after{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(StillSample());
        left->TriggerOnChange(TiltedSample());
        bias_before = controller.GetMotionValues()[0].emulated.GetGyroBias();
        controller.ReloadFromSettings();
        bias_after = controller.GetMotionValues()[0].emulated.GetGyroBias();
    });
    CHECK(bias_before[0] > 0.0f);
    CHECK(bias_after[0] == bias_before[0]);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A slot remapped to no motion device reports six-axis at rest", "[hid][six_axis]") {
    // The last sample, gyro included, came from the device the slot no longer has.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        MapMotions("");
        controller.ReloadFromSettings();
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("The console sensor reports at rest without samples and after a remap",
          "[hid][six_axis]") {
    // Its motion is player 1's first; the second device (the Android virtual pad) never reports
    // here.
    SixAxisHarness harness{""};
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    auto motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
    CHECK(motion.is_at_rest);

    MapMotions(TestMotion);
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    motions[0]->TriggerOnChange(StillSample());
    motions[0]->TriggerOnChange(TiltedSample());
    motion = console.GetMotion();
    CheckTilted(motion.accel, motion.gyro);
    CHECK(motion.gyro_bias[0] > 0.0f);
    CHECK_FALSE(motion.is_at_rest);

    console.ReloadFromSettings();
    motion = console.GetMotion();
    CheckTilted(motion.accel, motion.gyro);

    MapMotions("");
    console.ReloadFromSettings();
    motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
    CHECK(motion.gyro_bias[0] == 0.0f);
    CHECK(motion.is_at_rest);
}

TEST_CASE("The console sensor the virtual motion feeds keeps its sample and bias",
          "[hid][six_axis]") {
    SixAxisHarness harness{""};
    VirtualMotion virtual_motion;
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(console_virtual_motion != nullptr);
    console_virtual_motion->TriggerOnChange(StillSample());
    console_virtual_motion->TriggerOnChange(TiltedSample());
    const auto before = console.GetMotion();
    CHECK(before.gyro_bias[0] > 0.0f);

    console.ReloadFromSettings();
    const auto after = console.GetMotion();
    CheckTilted(after.accel, after.gyro);
    CHECK(after.gyro_bias[0] == before.gyro_bias[0]);
    CHECK_FALSE(after.is_at_rest);
}
