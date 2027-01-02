// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <optional>

#include <SDL3/SDL.h>

namespace InputCommon {

// Windows can keep reporting the last ordinary Bluetooth input after SDL switches to
// enhanced reports. Defer the first sensor request while leaving normal input available.
class SwitchProMotionStart {
public:
    using Clock = std::chrono::steady_clock;

    static bool HasExpectedLayout(SDL_Joystick* joystick) {
        // The HIDAPI Switch driver reports four signed stick axes followed by two triggers.
        return SDL_GetNumJoystickAxes(joystick) == 6 && SDL_GetNumJoystickHats(joystick) == 1;
    }

    static bool IsNeutral(SDL_Joystick* joystick) {
        constexpr int center = SDL_JOYSTICK_AXIS_MAX * 15 / 100;
        for (int i = 0; i < 4; ++i) {
            const int axis = SDL_GetJoystickAxis(joystick, i);
            if (axis < -center || axis > center) {
                return false;
            }
        }
        for (int i = 4; i < 6; ++i) {
            if (SDL_GetJoystickAxis(joystick, i) > SDL_JOYSTICK_AXIS_MIN + center) {
                return false;
            }
        }
        const int buttons = SDL_GetNumJoystickButtons(joystick);
        for (int i = 0; i < buttons; ++i) {
            if (SDL_GetJoystickButton(joystick, i)) {
                return false;
            }
        }
        return SDL_GetJoystickHat(joystick, 0) == SDL_HAT_CENTERED;
    }

    bool Ready(Clock::time_point now, bool neutral) {
        if (!neutral) {
            since.reset();
            return false;
        }
        // A stalled event loop is not evidence that the controls stayed neutral.
        if (!since || now - last_sample > std::chrono::milliseconds{50}) {
            since = now;
        }
        last_sample = now;
        return now - *since >= std::chrono::milliseconds{80};
    }

private:
    std::optional<Clock::time_point> since;
    Clock::time_point last_sample{};
};

} // namespace InputCommon
