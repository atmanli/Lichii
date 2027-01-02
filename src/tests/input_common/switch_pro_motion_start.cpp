// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "input_common/helpers/switch_pro_motion_start.h"

namespace {
using namespace std::chrono_literals;
using InputCommon::SwitchProMotionStart;

TEST_CASE("Switch Pro motion waits for a continuous neutral interval", "[input_common]") {
    SwitchProMotionStart start;
    const auto t = SwitchProMotionStart::Clock::time_point{};
    CHECK_FALSE(start.Ready(t, true));
    CHECK_FALSE(start.Ready(t + 40ms, true));
    CHECK_FALSE(start.Ready(t + 79ms, false));
    CHECK_FALSE(start.Ready(t + 5s, false));
    CHECK_FALSE(start.Ready(t + 5010ms, true));
    CHECK_FALSE(start.Ready(t + 5050ms, true));
    CHECK_FALSE(start.Ready(t + 5089ms, true));
    CHECK(start.Ready(t + 5090ms, true));
}

TEST_CASE("Switch Pro motion does not count a pause in input polling", "[input_common]") {
    SwitchProMotionStart start;
    const auto t = SwitchProMotionStart::Clock::time_point{};
    CHECK_FALSE(start.Ready(t, true));
    CHECK_FALSE(start.Ready(t + 110ms, true));
    CHECK_FALSE(start.Ready(t + 150ms, true));
    CHECK(start.Ready(t + 190ms, true));
}

TEST_CASE("Switch Pro neutral check covers sticks, triggers, buttons and hat", "[input_common]") {
    REQUIRE(SDL_InitSubSystem(SDL_INIT_JOYSTICK));
    SCOPE_EXIT {
        SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
    };

    // Synthetic HIDAPI layout. Triggers rest at the minimum value, not at zero.
    SDL_VirtualJoystickDesc desc{};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = 6;
    desc.nbuttons = 16;
    desc.nhats = 1;
    const auto id = SDL_AttachVirtualJoystick(&desc);
    REQUIRE(id != 0);
    SCOPE_EXIT {
        SDL_DetachVirtualJoystick(id);
    };
    auto* const pad = SDL_OpenJoystick(id);
    REQUIRE(pad != nullptr);
    SCOPE_EXIT {
        SDL_CloseJoystick(pad);
    };
    REQUIRE(SwitchProMotionStart::HasExpectedLayout(pad));
    const auto neutral = [&] {
        SDL_UpdateJoysticks();
        return SwitchProMotionStart::IsNeutral(pad);
    };
    REQUIRE(SDL_SetJoystickVirtualAxis(pad, 4, SDL_JOYSTICK_AXIS_MIN));
    REQUIRE(SDL_SetJoystickVirtualAxis(pad, 5, SDL_JOYSTICK_AXIS_MIN));
    REQUIRE(neutral());
    for (int i = 0; i < 6; ++i) {
        REQUIRE(SDL_SetJoystickVirtualAxis(pad, i, SDL_JOYSTICK_AXIS_MAX));
        CHECK_FALSE(neutral());
        if (i < 4) {
            REQUIRE(SDL_SetJoystickVirtualAxis(pad, i, SDL_JOYSTICK_AXIS_MIN));
            CHECK_FALSE(neutral());
        }
        REQUIRE(SDL_SetJoystickVirtualAxis(pad, i, i < 4 ? -1000 : SDL_JOYSTICK_AXIS_MIN));
        CHECK(neutral());
    }
    REQUIRE(SDL_SetJoystickVirtualButton(pad, 15, true));
    CHECK_FALSE(neutral());
    REQUIRE(SDL_SetJoystickVirtualButton(pad, 15, false));
    REQUIRE(SDL_SetJoystickVirtualHat(pad, 0, SDL_HAT_LEFTDOWN));
    CHECK_FALSE(neutral());
    REQUIRE(SDL_SetJoystickVirtualHat(pad, 0, SDL_HAT_CENTERED));
    CHECK(neutral());
}
} // namespace
