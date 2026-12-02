// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii_cmd/emu_window/display_target.h"

using EmuWindow::DisplayTargetInRange;

TEST_CASE("A --display index targets only a connected display", "[lichii_cmd][display]") {
    CHECK(DisplayTargetInRange(0, 1));        // the only display
    CHECK(DisplayTargetInRange(0, 3));
    CHECK(DisplayTargetInRange(2, 3));        // last valid index
    CHECK_FALSE(DisplayTargetInRange(3, 3));  // one past the end falls back to primary
    CHECK_FALSE(DisplayTargetInRange(99, 3));
    CHECK_FALSE(DisplayTargetInRange(0, 0));  // no displays connected at all
    CHECK_FALSE(DisplayTargetInRange(-1, 3)); // option not given: caller skips placement
}
