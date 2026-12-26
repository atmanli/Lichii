// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "input_common/input_engine.h"

namespace {
class TestMotionEngine final : public InputCommon::InputEngine {
public:
    TestMotionEngine() : InputEngine("winmotion-test") {}
    using InputEngine::SetMotion;
};
}

TEST_CASE("Native motion reset clears stored sample during configuration without mapping",
          "[input][winmotion]") {
    using namespace InputCommon;
    TestMotionEngine engine;
    const PadIdentifier native{}, other{.port = 1};
    for (const auto& pad : {native, other}) {
        engine.PreSetController(pad);
        engine.PreSetMotion(pad, 0);
    }
    const BasicMotion sample{.gyro_x = 1.0f, .accel_z = 1.0f, .delta_timestamp = 10000};
    engine.SetMotion(native, 0, sample);
    engine.SetMotion(other, 0, sample);

    unsigned updates = 0;
    unsigned mappings = 0;
    engine.SetCallback({native, EngineInputType::Motion, 0, {[&] { ++updates; }}});
    engine.SetMappingCallback({[&](const MappingData&) { ++mappings; }});
    engine.BeginConfiguration();
    engine.SetMotion(native, 0, sample); // Establish mapping baseline.
    updates = 0;
    engine.ResetControllerInput(native);
    const auto cleared = engine.GetMotion(native, 0);
    CHECK(cleared.gyro_x == 0.0f);
    CHECK(cleared.gyro_y == 0.0f);
    CHECK(cleared.gyro_z == 0.0f);
    CHECK(cleared.accel_x == 0.0f);
    CHECK(cleared.accel_y == 0.0f);
    CHECK(cleared.accel_z == 0.0f);
    CHECK(cleared.delta_timestamp == 0);
    CHECK(updates == 1);
    CHECK(mappings == 0);
    CHECK(engine.GetMotion(other, 0).gyro_x == sample.gyro_x);
    engine.EndConfiguration();
    CHECK(engine.GetMotion(native, 0).gyro_x == 0.0f);
    engine.SetMotion(native, 0, sample);
    CHECK(engine.GetMotion(native, 0).gyro_x == sample.gyro_x);
    CHECK(engine.GetMotion(native, 0).accel_z == sample.accel_z);
    CHECK(engine.GetMotion(native, 0).delta_timestamp == sample.delta_timestamp);
    CHECK(updates == 2);
}
