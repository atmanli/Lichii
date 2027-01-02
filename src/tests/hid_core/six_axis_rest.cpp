// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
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
#include "hid_core/frontend/input_converter.h"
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
// A second engine, for a slot remapped to another engine's device.
constexpr char OtherEngine[] = "six_axis_rest_test_other";

// Mapped motion devices that report only when the test triggers them, as a key motion does
// before its first press, by motion slot. A Pro Controller's samples come from the first slot.
std::array<Common::Input::InputDevice*, Settings::NativeMotion::NumMotions> motions{};
int motions_created{};

// Run once by the next device creation of InputFactory (before the new device takes its slot in
// `motions`) or of VirtualFactory: a report that lands in the middle of an input reload.
std::function<void()> on_next_create;
std::function<void()> on_next_virtual_create;

// A device engine for player 1's DRight button, whose battery device LoadDevices creates after
// the new motion devices have their callbacks and before the old ones are replaced.
constexpr char HookEngine[] = "six_axis_rest_hook";
std::function<void()> on_battery_create;

struct HookFactory final : Common::Input::Factory<Common::Input::InputDevice> {
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        if (params.Has("battery")) {
            if (auto hook = std::exchange(on_battery_create, nullptr)) {
                hook();
            }
        }
        return std::make_unique<Common::Input::InputDevice>();
    }
};

struct InputFactory final : Common::Input::Factory<Common::Input::InputDevice> {
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        if (auto hook = std::exchange(on_next_create, nullptr)) {
            hook();
        }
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
        if (auto hook = std::exchange(on_next_virtual_create, nullptr)) {
            hook();
        }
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
// The same engine's device used as axis motion: a gyro-only source.
const std::string TestAxisMotion = fmt::format("engine:{},axis_x:0,axis_y:1,axis_z:2", Engine);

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

// What a driver reports for a motion it resets (a disconnected or timed-out device) or for a
// report without motion: an all-zero sample.
Common::Input::CallbackStatus ZeroSample() {
    return Common::Input::CallbackStatus{.type = Common::Input::InputType::Motion};
}

// A gyro-only source's sample (mouse motion, axes used as motion): turning about y, with no
// accelerometer and so zero acceleration.
Common::Input::CallbackStatus GyroOnlySample() {
    Common::Input::CallbackStatus sample{.type = Common::Input::InputType::Motion};
    sample.motion_status.gyro.y.raw_value = 0.5f;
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
        on_next_create = nullptr;
        on_next_virtual_create = nullptr;
        on_battery_create = nullptr;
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

// Player 1's motions on another engine's device, registered for one test.
struct OtherEngineMotion {
    OtherEngineMotion() {
        Common::Input::RegisterInputFactory(OtherEngine, std::make_shared<InputFactory>());
    }
    ~OtherEngineMotion() {
        Common::Input::UnregisterInputFactory(OtherEngine);
    }
};

// Remaps player 1's motions to `motion`, reloads, and checks the slot reads at rest right after.
void RemapAndCheckAtRest(Core::HID::EmulatedController& controller, const std::string& motion) {
    MapMotions(motion);
    controller.ReloadFromSettings();
    const auto values = controller.GetMotionValues();
    CHECK_FALSE(values[0].has_sample);
    CHECK(values[0].emulated.GetGyroBias()[0] == 0.0f);
    const auto motions_now = controller.GetMotions();
    CheckAccelGyro(motions_now[0].accel, motions_now[0].gyro);
    CHECK(motions_now[0].is_at_rest);
}

// Turns player 1's first motion device as a gyro-only source, stops it with an all-zero report,
// and checks the rotation turned so far stays.
void CheckGyroOnlyStopKeepsRotation(Core::HID::EmulatedController& controller) {
    REQUIRE(motions[0] != nullptr);
    for (int report = 0; report < 4; ++report) {
        motions[0]->TriggerOnChange(GyroOnlySample());
    }
    const auto turning = controller.GetMotions()[0].rotation;
    REQUIRE(turning[1] > 0.0f);
    motions[0]->TriggerOnChange(ZeroSample());
    const auto stopped = controller.GetMotions()[0];
    CHECK(controller.GetMotionValues()[0].has_sample);
    CHECK(stopped.rotation[1] == turning[1]);
    CHECK(stopped.gyro[1] == 0.0f);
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

TEST_CASE("A slot remapped to another engine's device reports six-axis at rest",
          "[hid][six_axis]") {
    // The last sample came from the device the slot no longer has, as for a remap to no motion
    // device.
    SixAxisHarness harness{TestMotion};
    OtherEngineMotion other;
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        motions[0]->TriggerOnChange(TiltedSample());
        RemapAndCheckAtRest(controller, fmt::format("engine:{}", OtherEngine));
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A slot remapped to another pad of the same engine reports six-axis at rest",
          "[hid][six_axis]") {
    // For example SDL pad A to pad B, or UDP pad 0 to pad 1.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        motions[0]->TriggerOnChange(TiltedSample());
        RemapAndCheckAtRest(controller, fmt::format("{},port:1", TestMotion));
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A temporary controller and the saved one's return start the motion slot at rest",
          "[hid][six_axis]") {
    // The saved pad drops out, another one stands in for it, and the saved one comes back.
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        const auto check_rests = [&controller] {
            const auto values = controller.GetMotionValues();
            CHECK_FALSE(values[0].has_sample);
            CHECK(values[0].emulated.GetGyroBias()[0] == 0.0f);
            const auto motion = controller.GetMotions()[0];
            CheckAccelGyro(motion.accel, motion.gyro);
            CHECK(motion.is_at_rest);
        };
        const auto report = [&controller] {
            REQUIRE(motions[0] != nullptr);
            motions[0]->TriggerOnChange(StillSample());
            motions[0]->TriggerOnChange(TiltedSample());
            CHECK(controller.GetMotionValues()[0].has_sample);
        };
        report();

        Core::HID::ControllerMotionParams replacement;
        for (std::size_t slot = 0; slot < replacement.size(); ++slot) {
            replacement[slot] =
                Common::ParamPackage{fmt::format("{},port:1,slot:{}", TestMotion, slot)};
        }
        controller.SetTemporaryInputParams({}, {}, replacement);
        check_rests();
        report();
        // Saving the configuration leaves the saved pad's mapping and this one's sample alone.
        controller.SaveCurrentConfig();
        CHECK(controller.GetMotionValues()[0].has_sample);

        controller.RestoreSavedInputParams();
        check_rests();
        // The saved pad reports again: its state is not what it was before it dropped out.
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        CHECK(controller.GetMotionValues()[0].emulated.GetGyroBias()[0] == 0.0f);

        // A replacement without a motion sensor leaves the slot at rest too.
        controller.SetTemporaryInputParams({}, {}, {});
        check_rests();
        controller.RestoreSavedInputParams();
        check_rests();
        motions[0]->TriggerOnChange(TiltedSample());
    });
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A slot the virtual motion feeds keeps its sample when remapped to another device",
          "[hid][six_axis]") {
    // The virtual motion feeds the slot whatever its mapping, so a remap leaves its sample.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{true};
    Common::Vec<f32, 3> bias_before{};
    Common::Vec<f32, 3> bias_after{};
    bool has_sample{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(StillSample());
        left->TriggerOnChange(TiltedSample());
        bias_before = controller.GetMotionValues()[0].emulated.GetGyroBias();
        MapMotions(fmt::format("{},port:1", TestMotion));
        controller.ReloadFromSettings();
        const auto values = controller.GetMotionValues();
        has_sample = values[0].has_sample;
        bias_after = values[0].emulated.GetGyroBias();
    });
    CHECK(has_sample);
    CHECK(bias_before[0] > 0.0f);
    CHECK(bias_after[0] == bias_before[0]);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A mapping that spells out the default port keeps the device's sample",
          "[hid][six_axis]") {
    // A missing port and "port:0" select the same device.
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        MapMotions(fmt::format("{},port:0,pad:0", TestMotion));
        controller.ReloadFromSettings();
        CHECK(controller.GetMotionValues()[0].has_sample);
    });
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A motion device's identity counts missing pad keys as their defaults",
          "[hid][six_axis]") {
    using Common::ParamPackage;
    using Core::HID::MotionDeviceIdentity;
    const auto identity = [](const char* params) {
        return MotionDeviceIdentity(ParamPackage{params});
    };
    CHECK(identity("engine:sdl,motion:0") == identity("engine:sdl,port:0,motion:0"));
    CHECK(identity("engine:sdl,motion:0") == identity("engine:sdl,pad:0,motion:0"));
    // An empty guid is the factory's default (a nil UUID). A serialized "guid:" is no valid pair,
    // so set it.
    ParamPackage empty_guid{"engine:sdl,motion:0"};
    empty_guid.Set("guid", std::string{});
    CHECK(identity("engine:sdl,motion:0") == MotionDeviceIdentity(empty_guid));
    CHECK(identity("motion:0") == identity("engine:null,motion:0"));
    CHECK(identity("engine:sdl,motion:0") != identity("engine:sdl,port:1,motion:0"));
    CHECK(identity("engine:sdl,motion:0") != identity("engine:sdl,pad:1,motion:0"));
    CHECK(identity("engine:sdl,motion:0") != identity("engine:sdl,guid:abc,motion:0"));
    CHECK(identity("engine:sdl,motion:0") != identity("engine:udp,motion:0"));
    // Which of the other keys a mapping has selects the device type: no defaults for them.
    CHECK(identity("engine:sdl,axis_x:0,axis_y:1,axis_z:2") !=
          identity("engine:sdl,axis_x:0,axis_y:1"));
    CHECK(identity("engine:sdl,motion:0") != identity("engine:sdl,motion:1"));
}

TEST_CASE("A new device's report during the reload replaces the rest state", "[hid][six_axis]") {
    // A device can report as soon as its callback is set, before the reload's restore. Axis
    // motion only reports on change, so that report may be the only one for a while.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{true};
    bool has_sample{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        MapMotions(fmt::format("{},port:1", TestMotion));
        // The virtual devices are created after the mapped ones are in place.
        on_next_virtual_create = [] {
            REQUIRE(motions[0] != nullptr);
            motions[0]->TriggerOnChange(TiltedSample());
        };
        controller.ReloadFromSettings();
        REQUIRE_FALSE(on_next_virtual_create);
        has_sample = controller.GetMotionValues()[0].has_sample;
    });
    CHECK(has_sample);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("The replaced device's report after the new device's keeps the new sample",
          "[hid][six_axis]") {
    // While LoadDevices builds the rest, the new motion device can already report and the old
    // one is still in place: a later report from the old one must not count.
    SixAxisHarness harness{TestMotion};
    Common::Input::RegisterInputFactory(HookEngine, std::make_shared<HookFactory>());
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory(HookEngine);
    };
    Settings::values.players.GetValue()[0].buttons[Settings::NativeButton::DRight] =
        fmt::format("engine:{},button:0", HookEngine);
    bool at_rest{true};
    bool has_sample{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        auto* const old = motions[0];
        MapMotions(fmt::format("{},port:1", TestMotion));
        on_battery_create = [old] {
            REQUIRE(motions[0] != nullptr);
            REQUIRE(motions[0] != old);
            motions[0]->TriggerOnChange(TiltedSample());
            old->TriggerOnChange(StillSample());
        };
        controller.ReloadFromSettings();
        REQUIRE_FALSE(on_battery_create);
        has_sample = controller.GetMotionValues()[0].has_sample;
    });
    CHECK(has_sample);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("The replaced device's late report leaves the virtual motion's sample alone",
          "[hid][six_axis]") {
    // The new device reported, then the virtual motion, then the replaced device.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    Common::Input::RegisterInputFactory(HookEngine, std::make_shared<HookFactory>());
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory(HookEngine);
    };
    Settings::values.players.GetValue()[0].buttons[Settings::NativeButton::DRight] =
        fmt::format("engine:{},button:0", HookEngine);
    bool at_rest{true};
    bool virtual_sample{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        REQUIRE(player1_virtual_motions.size() >= 2);
        auto* const old = motions[0];
        // Still in place during the hook: the virtual devices are replaced after the motion ones.
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        MapMotions(fmt::format("{},port:1", TestMotion));
        on_battery_create = [old, left] {
            REQUIRE(motions[0] != nullptr);
            motions[0]->TriggerOnChange(StillSample());
            left->TriggerOnChange(TiltedSample());
            old->TriggerOnChange(StillSample());
        };
        controller.ReloadFromSettings();
        REQUIRE_FALSE(on_battery_create);
        virtual_sample = controller.GetMotionValues()[0].virtual_sample;
    });
    CHECK(virtual_sample);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("The replaced device's late report is ignored after the new device's zero report",
          "[hid][six_axis]") {
    // The new device's first report is all zero, then the virtual motion reports, then the
    // replaced device: its report must not take the slot.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    Common::Input::RegisterInputFactory(HookEngine, std::make_shared<HookFactory>());
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory(HookEngine);
    };
    Settings::values.players.GetValue()[0].buttons[Settings::NativeButton::DRight] =
        fmt::format("engine:{},button:0", HookEngine);
    bool at_rest{true};
    bool virtual_sample{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        REQUIRE(player1_virtual_motions.size() >= 2);
        auto* const old = motions[0];
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        MapMotions(fmt::format("{},port:1", TestMotion));
        on_battery_create = [old, left] {
            REQUIRE(motions[0] != nullptr);
            motions[0]->TriggerOnChange(ZeroSample());
            left->TriggerOnChange(TiltedSample());
            old->TriggerOnChange(StillSample());
        };
        controller.ReloadFromSettings();
        REQUIRE_FALSE(on_battery_create);
        virtual_sample = controller.GetMotionValues()[0].virtual_sample;
    });
    CHECK(virtual_sample);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A new device's report during the reload starts without the old gyro bias",
          "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{true};
    Common::Vec<f32, 3> bias_before{};
    Common::Vec<f32, 3> bias_after{};
    Common::Vec<f32, 3> gyro_after{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        motions[0]->TriggerOnChange(TiltedSample());
        bias_before = controller.GetMotionValues()[0].emulated.GetGyroBias();
        MapMotions(fmt::format("{},port:1", TestMotion));
        on_next_virtual_create = [] {
            REQUIRE(motions[0] != nullptr);
            motions[0]->TriggerOnChange(TiltedSample());
        };
        controller.ReloadFromSettings();
        REQUIRE_FALSE(on_next_virtual_create);
        bias_after = controller.GetMotionValues()[0].emulated.GetGyroBias();
        gyro_after = controller.GetMotions()[0].gyro;
    });
    REQUIRE(bias_before[0] > 0.0f);
    CHECK(bias_after[0] == 0.0f);
    // The tilted sample's gyro x is 0: nothing subtracted from it.
    CHECK(gyro_after[0] == 0.0f);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A new device's first sample keeps a pending calibration", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    Common::Vec<f32, 3> bias{};
    SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        MapMotions(fmt::format("{},port:1", TestMotion));
        controller.ReloadFromSettings();
        controller.StartMotionCalibration();
        REQUIRE(motions[0] != nullptr);
        // Moving: only a calibration learns a bias from it.
        motions[0]->TriggerOnChange(TiltedSample());
        bias = controller.GetMotionValues()[0].emulated.GetGyroBias();
    });
    CHECK(bias[1] > 0.0f);
}

TEST_CASE("The virtual motion's samples after a mapped device's keep integrating",
          "[hid][six_axis]") {
    // Only a newer mapped device's first sample starts the motion input afresh, not the
    // virtual motion's samples.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{};
    Common::Vec<f32, 3> rotation_mapped{};
    Common::Vec<f32, 3> rotation_virtual{};
    SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        REQUIRE(motions[0] != nullptr);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        motions[0]->TriggerOnChange(TiltedSample());
        rotation_mapped = controller.GetMotions()[0].rotation;
        left->TriggerOnChange(TiltedSample());
        left->TriggerOnChange(TiltedSample());
        rotation_virtual = controller.GetMotions()[0].rotation;
    });
    REQUIRE(rotation_mapped[1] > 0.0f);
    // Three equal steps in all.
    CHECK(rotation_virtual[1] > 2.5f * rotation_mapped[1]);
}

TEST_CASE("A mapped device's zero reports keep the virtual motion's gyro bias", "[hid][six_axis]") {
    // They leave the phone's sample alone (see above), and with it what it learned.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{};
    Common::Vec<f32, 3> bias_before{};
    Common::Vec<f32, 3> bias_after{};
    SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        REQUIRE(motions[0] != nullptr);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(StillSample());
        left->TriggerOnChange(TiltedSample());
        bias_before = controller.GetMotionValues()[0].emulated.GetGyroBias();
        motions[0]->TriggerOnChange(ZeroSample());
        bias_after = controller.GetMotionValues()[0].emulated.GetGyroBias();
    });
    REQUIRE(bias_before[0] > 0.0f);
    CHECK(bias_after[0] == bias_before[0]);
}

TEST_CASE("A mapped device's first sample does not take the virtual motion's gyro bias",
          "[hid][six_axis]") {
    // The phone's learned bias is its own sensor's: a mapped device that takes the slot starts
    // without it.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{};
    Common::Vec<f32, 3> bias_before{};
    Common::Vec<f32, 3> bias_after{};
    SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        REQUIRE(motions[0] != nullptr);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(StillSample());
        bias_before = controller.GetMotionValues()[0].emulated.GetGyroBias();
        motions[0]->TriggerOnChange(TiltedSample());
        bias_after = controller.GetMotionValues()[0].emulated.GetGyroBias();
    });
    REQUIRE(bias_before[0] > 0.0f);
    CHECK(bias_after[0] == 0.0f);
}

TEST_CASE("The replaced device's report during the reload is dropped", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        MapMotions(fmt::format("{},port:1", TestMotion));
        // Runs while the new device is created, when the old one is still in place.
        on_next_create = [old = motions[0]] { old->TriggerOnChange(TiltedSample()); };
        controller.ReloadFromSettings();
        REQUIRE_FALSE(on_next_create);
        CHECK_FALSE(controller.GetMotionValues()[0].has_sample);
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A remapped slot's new device replaces the rest state", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    OtherEngineMotion other;
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        MapMotions(fmt::format("engine:{}", OtherEngine));
        controller.ReloadFromSettings();
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
    });
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("A new display label keeps the device's sample", "[hid][six_axis]") {
    // Assigning a controller relabels its mappings without changing the device.
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        auto param = controller.GetMotionParam(0);
        param.Set("display", "Pad");
        controller.SetMotionParam(0, param);
        CHECK(controller.GetMotionValues()[0].has_sample);
    });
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

TEST_CASE("An all-zero motion report on a mapped slot reports six-axis at rest",
          "[hid][six_axis]") {
    // A device whose reports carry no motion (a sender with motion off, a pad without sensors):
    // it never reports acceleration.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(ZeroSample());
        motions[0]->TriggerOnChange(ZeroSample());
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("An all-zero motion report after a sample returns the slot to rest", "[hid][six_axis]") {
    // A device that disconnects or times out: its driver resets the motion to zero, once or on
    // every report from then on.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(StillSample());
        motions[0]->TriggerOnChange(TiltedSample());
        REQUIRE(controller.GetMotionValues()[0].emulated.GetGyroBias()[0] > 0.0f);
        motions[0]->TriggerOnChange(ZeroSample());
        CHECK_FALSE(controller.GetMotionValues()[0].has_sample);
        CHECK(controller.GetMotionValues()[0].emulated.GetGyroBias()[0] == 0.0f);
        motions[0]->TriggerOnChange(ZeroSample());
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("An all-zero motion report stays at rest across a reload", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        motions[0]->TriggerOnChange(ZeroSample());
        controller.ReloadFromSettings();
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A sample after an all-zero motion report replaces the rest state", "[hid][six_axis]") {
    // A device that comes back reports again.
    SixAxisHarness harness{TestMotion};
    bool at_rest{true};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        motions[0]->TriggerOnChange(ZeroSample());
        motions[0]->TriggerOnChange(TiltedSample());
    });
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("Axes used as motion keep their rotation when they stop", "[hid][six_axis]") {
    // A stick or axes mapped as motion: no accelerometer, and an all-zero report when centred.
    SixAxisHarness harness{TestAxisMotion};
    bool at_rest{};
    SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        CheckGyroOnlyStopKeepsRotation(controller);
    });
}

TEST_CASE("A motion slot mapped to two axes reports six-axis at rest", "[hid][six_axis]") {
    // Two axes are a stick device, not axis motion: its reports convert to all-zero motion.
    SixAxisHarness harness{fmt::format("engine:{},axis_x:0,axis_y:1", Engine)};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(ZeroSample());
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A motion slot mapped to a button and three axes reports six-axis at rest",
          "[hid][six_axis]") {
    // A button with axes is a touch device, not axis motion: its reports convert to all-zero
    // motion.
    SixAxisHarness harness{fmt::format("engine:{},button:0,axis_x:0,axis_y:1,axis_z:2", Engine)};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(ZeroSample());
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("Mouse motion keeps its rotation when it stops", "[hid][six_axis]") {
    // The mouse engine's motion has no accelerometer, and reports all zero when the mouse stops.
    SixAxisHarness harness{"engine:mouse,motion:0"};
    Common::Input::RegisterInputFactory("mouse", std::make_shared<InputFactory>());
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory("mouse");
    };
    bool at_rest{};
    SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        CheckGyroOnlyStopKeepsRotation(controller);
    });
}

TEST_CASE("A slot remapped from a device with acceleration to a gyro-only one keeps rotation",
          "[hid][six_axis]") {
    // The class of a slot's source comes from its mapping, set at the reload.
    SixAxisHarness harness{TestMotion};
    bool at_rest{};
    SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        MapMotions(TestAxisMotion);
        controller.ReloadFromSettings();
        CheckGyroOnlyStopKeepsRotation(controller);
    });
}

TEST_CASE("Axes used as motion stay gyro-only across a reload", "[hid][six_axis]") {
    SixAxisHarness harness{TestAxisMotion};
    bool at_rest{};
    SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        // Checked after each of two reloads, so a class that changed from one load to the next
        // would show.
        for (int reload = 0; reload < 2; ++reload) {
            controller.ReloadFromSettings();
            CheckGyroOnlyStopKeepsRotation(controller);
        }
    });
}

TEST_CASE("A slot remapped from a gyro-only source to a device with acceleration rests on zero",
          "[hid][six_axis]") {
    SixAxisHarness harness{TestAxisMotion};
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(GyroOnlySample());
        MapMotions(TestMotion);
        controller.ReloadFromSettings();
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
        motions[0]->TriggerOnChange(ZeroSample());
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("A mapped device's all-zero reports leave the virtual motion's sample alone",
          "[hid][six_axis]") {
    // The virtual motion (a phone's sensor) feeds the slot whatever its mapping. A mapped device
    // without motion keeps sending all-zero reports; they have no sample of their own to
    // withdraw.
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    bool at_rest{true};
    Common::Vec<f32, 3> rotation_before{};
    Common::Vec<f32, 3> rotation_after{};
    bool virtual_sample{};
    const auto state = SampleOnce(at_rest, [&](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        REQUIRE(motions[0] != nullptr);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(TiltedSample());
        left->TriggerOnChange(TiltedSample());
        rotation_before = controller.GetMotions()[0].rotation;
        motions[0]->TriggerOnChange(ZeroSample());
        motions[0]->TriggerOnChange(ZeroSample());
        rotation_after = controller.GetMotions()[0].rotation;
        virtual_sample = controller.GetMotionValues()[0].virtual_sample;
    });
    REQUIRE(rotation_before[1] > 0.0f);
    CHECK(rotation_after[1] == rotation_before[1]);
    CHECK(virtual_sample);
    CHECK(state.attribute.is_connected == 1);
    CheckTilted(state.accel, state.gyro);
    CHECK_FALSE(at_rest);
}

TEST_CASE("An all-zero report from the virtual motion returns the slot to rest",
          "[hid][six_axis]") {
    // The virtual motion has an accelerometer: an all-zero report from it is no motion.
    SixAxisHarness harness{""};
    VirtualMotion virtual_motion;
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](Core::HID::EmulatedController& controller) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(TiltedSample());
        left->TriggerOnChange(ZeroSample());
        CHECK_FALSE(controller.GetMotionValues()[0].has_sample);
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("The virtual motion's all-zero report rests a slot whose mapping is gyro-only",
          "[hid][six_axis]") {
    // The virtual motion is never gyro-only, whatever the slot's own mapping.
    SixAxisHarness harness{TestAxisMotion};
    VirtualMotion virtual_motion;
    bool at_rest{};
    const auto state = SampleOnce(at_rest, [](auto&) {
        REQUIRE(player1_virtual_motions.size() >= 2);
        auto* const left = player1_virtual_motions[player1_virtual_motions.size() - 2];
        left->TriggerOnChange(TiltedSample());
        left->TriggerOnChange(ZeroSample());
    });
    CheckAtRest(state);
    CHECK(at_rest);
}

TEST_CASE("Only a report with every motion axis at zero counts as all-zero", "[hid][six_axis]") {
    CHECK(Core::HID::IsAllZeroMotion(Core::HID::TransformToMotion(ZeroSample())));
    for (std::size_t axis = 0; axis < 6; ++axis) {
        auto sample = ZeroSample();
        auto& status = sample.motion_status;
        std::array<Common::Input::AnalogStatus*, 6> axes{&status.accel.x, &status.accel.y,
                                                         &status.accel.z, &status.gyro.x,
                                                         &status.gyro.y,  &status.gyro.z};
        axes[axis]->raw_value = 0.001f;
        CHECK_FALSE(Core::HID::IsAllZeroMotion(Core::HID::TransformToMotion(sample)));
    }
}

TEST_CASE("Gyro-only motion sources are told from their mapping", "[hid][six_axis]") {
    using Common::ParamPackage;
    using Core::HID::IsGyroOnlyMotion;
    CHECK(IsGyroOnlyMotion(ParamPackage{"engine:mouse,motion:0"}));
    // As the input mapping writes mouse motion.
    CHECK(IsGyroOnlyMotion(ParamPackage{"engine:mouse,port:0,pad:1,motion:0,threshold:0.001"}));
    CHECK(IsGyroOnlyMotion(ParamPackage{"engine:mouse,axis_x:0,axis_y:1,axis_z:2"}));
    // A mouse mapping with one or two axes is an analog or stick device.
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:mouse,axis_x:0"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:mouse,axis_x:0,axis_y:1"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:mouse,port:1,pad:0"}));
    CHECK(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_x:0,axis_y:1,axis_z:2"}));
    // One or two axes are an analog or stick device, not axis motion (see InputFactory::Create).
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_x:0"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_y:1"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_z:2"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_x:0,axis_y:1"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_x:0,axis_z:2"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,axis_y:1,axis_z:2"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,motion:0"}));
    CHECK_FALSE(
        IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,motion:0,axis_x:0,axis_y:1,axis_z:2"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:joycon2link,port:0,motion:0"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:cemuhookudp,port:0,pad:0,motion:0"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:keyboard,code:65"}));
    // Built as another device before axis motion or mouse motion (see InputFactory::Create).
    CHECK_FALSE(
        IsGyroOnlyMotion(ParamPackage{"engine:sdl,port:0,button:0,axis_x:0,axis_y:1,axis_z:2"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:mouse,button:0"}));
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{"engine:mouse,motion:0,button:0"}));
    for (const char* const other_device : {"battery", "color", "camera", "nfc"}) {
        CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{
            fmt::format("engine:sdl,port:0,{}:0,axis_x:0,axis_y:1,axis_z:2", other_device)}));
        CHECK_FALSE(IsGyroOnlyMotion(
            ParamPackage{fmt::format("engine:mouse,motion:0,{}:0", other_device)}));
    }
    CHECK_FALSE(IsGyroOnlyMotion(ParamPackage{}));
}

TEST_CASE("The console sensor returns to rest on an all-zero motion report", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    motions[0]->TriggerOnChange(StillSample());
    motions[0]->TriggerOnChange(TiltedSample());
    auto motion = console.GetMotion();
    CheckTilted(motion.accel, motion.gyro);
    CHECK_FALSE(motion.is_at_rest);

    motions[0]->TriggerOnChange(ZeroSample());
    motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
    CHECK(motion.gyro_bias[0] == 0.0f);
    CHECK(motion.is_at_rest);

    console.ReloadFromSettings();
    motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
    CHECK(motion.is_at_rest);
}

TEST_CASE("The console sensor keeps a gyro-only source's rotation when it stops",
          "[hid][six_axis]") {
    SixAxisHarness harness{TestAxisMotion};
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    for (int report = 0; report < 4; ++report) {
        motions[0]->TriggerOnChange(GyroOnlySample());
    }
    const auto turning = console.GetMotion();
    REQUIRE(turning.rotation[1] > 0.0f);
    motions[0]->TriggerOnChange(ZeroSample());
    const auto stopped = console.GetMotion();
    CHECK(stopped.rotation[1] == turning.rotation[1]);
    CHECK(stopped.gyro[1] == 0.0f);
}

TEST_CASE("The console's virtual motion rests on zero with a gyro-only mapping",
          "[hid][six_axis]") {
    SixAxisHarness harness{TestAxisMotion};
    VirtualMotion virtual_motion;
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(console_virtual_motion != nullptr);
    console_virtual_motion->TriggerOnChange(TiltedSample());
    console_virtual_motion->TriggerOnChange(ZeroSample());
    const auto motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
    CHECK(motion.is_at_rest);
}

TEST_CASE("A mapped device's all-zero reports leave the console's virtual motion alone",
          "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(console_virtual_motion != nullptr);
    REQUIRE(motions[0] != nullptr);
    console_virtual_motion->TriggerOnChange(TiltedSample());
    console_virtual_motion->TriggerOnChange(TiltedSample());
    const auto before = console.GetMotion();
    REQUIRE(before.rotation[1] > 0.0f);
    motions[0]->TriggerOnChange(ZeroSample());
    const auto after = console.GetMotion();
    CHECK(after.rotation[1] == before.rotation[1]);
    CheckTilted(after.accel, after.gyro);
    CHECK_FALSE(after.is_at_rest);

    // The virtual motion's own all-zero report is no motion.
    console_virtual_motion->TriggerOnChange(ZeroSample());
    const auto zeroed = console.GetMotion();
    CheckAccelGyro(zeroed.accel, zeroed.gyro);
    CHECK(zeroed.is_at_rest);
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

TEST_CASE("The console sensor reports at rest when remapped to another pad", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    motions[0]->TriggerOnChange(StillSample());
    motions[0]->TriggerOnChange(TiltedSample());

    // A new threshold keeps the device, and its sample.
    auto param = Common::ParamPackage{Settings::values.players.GetValue()[0].motions[0]};
    param.Set("threshold", 0.01f);
    Settings::values.players.GetValue()[0].motions[0] = param.Serialize();
    console.ReloadFromSettings();
    auto motion = console.GetMotion();
    CheckTilted(motion.accel, motion.gyro);

    MapMotions(fmt::format("{},port:1", TestMotion));
    console.ReloadFromSettings();
    motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
    CHECK(motion.gyro_bias[0] == 0.0f);
    CHECK(motion.is_at_rest);
}

TEST_CASE("The console sensor keeps a new device's report during the reload", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    motions[0]->TriggerOnChange(StillSample());
    MapMotions(fmt::format("{},port:1", TestMotion));
    // The virtual motion's device is created after the mapped one has its callback.
    on_next_virtual_create = [] {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
    };
    console.ReloadFromSettings();
    REQUIRE_FALSE(on_next_virtual_create);
    const auto motion = console.GetMotion();
    CheckTilted(motion.accel, motion.gyro);
    CHECK_FALSE(motion.is_at_rest);
}

TEST_CASE("The console sensor's new device starts without the old gyro bias", "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    VirtualMotion virtual_motion;
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    motions[0]->TriggerOnChange(StillSample());
    motions[0]->TriggerOnChange(TiltedSample());
    REQUIRE(console.GetMotion().gyro_bias[0] > 0.0f);
    MapMotions(fmt::format("{},port:1", TestMotion));
    on_next_virtual_create = [] {
        REQUIRE(motions[0] != nullptr);
        motions[0]->TriggerOnChange(TiltedSample());
    };
    console.ReloadFromSettings();
    REQUIRE_FALSE(on_next_virtual_create);
    const auto motion = console.GetMotion();
    CHECK(motion.gyro_bias[0] == 0.0f);
    CHECK(motion.gyro[0] == 0.0f);
    CheckTilted(motion.accel, motion.gyro);
}

TEST_CASE("The console sensor drops the replaced device's report during the reload",
          "[hid][six_axis]") {
    SixAxisHarness harness{TestMotion};
    Core::HID::EmulatedConsole console;
    console.ReloadFromSettings();
    REQUIRE(motions[0] != nullptr);
    MapMotions(fmt::format("{},port:1", TestMotion));
    on_next_create = [old = motions[0]] { old->TriggerOnChange(TiltedSample()); };
    console.ReloadFromSettings();
    REQUIRE_FALSE(on_next_create);
    const auto motion = console.GetMotion();
    CheckAccelGyro(motion.accel, motion.gyro);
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
