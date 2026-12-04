// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "lichii_cmd/emu_window/display_target.h"

using EmuWindow::DisplayTargetInRange;
using EmuWindow::FitWindowToArea;
using EmuWindow::ParseDisplayIndex;

TEST_CASE("A --display index targets only a connected display", "[lichii_cmd][display]") {
    CHECK(DisplayTargetInRange(0, 1));        // the only display
    CHECK(DisplayTargetInRange(0, 3));
    CHECK(DisplayTargetInRange(2, 3));        // last valid index
    CHECK_FALSE(DisplayTargetInRange(3, 3));  // one past the end falls back to primary
    CHECK_FALSE(DisplayTargetInRange(99, 3));
    CHECK_FALSE(DisplayTargetInRange(0, 0));  // no displays connected at all
    CHECK_FALSE(DisplayTargetInRange(-1, 3)); // option not given: caller skips placement
}

TEST_CASE("--display parses digits only", "[lichii_cmd][display]") {
    CHECK((ParseDisplayIndex("0") == std::optional<int>{0}));
    CHECK((ParseDisplayIndex("2") == std::optional<int>{2}));
    CHECK((ParseDisplayIndex("007") == std::optional<int>{7}));
    CHECK_FALSE(ParseDisplayIndex("").has_value());
    CHECK_FALSE(ParseDisplayIndex("abc").has_value());
    CHECK_FALSE(ParseDisplayIndex("1x").has_value());
    CHECK_FALSE(ParseDisplayIndex("-1").has_value());
    CHECK_FALSE(ParseDisplayIndex("+1").has_value());
    CHECK_FALSE(ParseDisplayIndex(" 1").has_value());
}

TEST_CASE("--display numeric values past any display count stay set", "[lichii_cmd][display]") {
    // 256 and 99999999999999999999 are numeric: they must not be treated as malformed, so
    // placement takes the primary-display fallback instead of being skipped.
    const auto a = ParseDisplayIndex("256");
    REQUIRE(a.has_value());
    CHECK_FALSE(DisplayTargetInRange(*a, 4));
    const auto b = ParseDisplayIndex("99999999999999999999");
    REQUIRE(b.has_value());
    CHECK((*b >= 0));
    CHECK_FALSE(DisplayTargetInRange(*b, 4));
}

TEST_CASE("A window is fitted inside a smaller display and keeps its aspect", "[lichii_cmd][display]") {
    // Default window 1296x759 on an 854x480 display: height is the tighter side.
    const auto small = FitWindowToArea(1296, 759, 854, 480);
    CHECK((small.width <= 854));
    CHECK((small.height == 480));
    CHECK((small.width == 1296 * 480 / 759));
    // Width is the tighter side on a tall, narrow area.
    const auto narrow = FitWindowToArea(1296, 759, 648, 2000);
    CHECK((narrow.width == 648));
    CHECK((narrow.height == 759 * 648 / 1296));
}

TEST_CASE("A window that fits, or an unusable area, is left alone", "[lichii_cmd][display]") {
    const auto fits = FitWindowToArea(1296, 759, 1920, 1080);
    CHECK((fits.width == 1296));
    CHECK((fits.height == 759));
    const auto exact = FitWindowToArea(1296, 759, 1296, 759);
    CHECK((exact.width == 1296));
    CHECK((exact.height == 759));
    const auto no_area = FitWindowToArea(1296, 759, 0, 0);
    CHECK((no_area.width == 1296));
    CHECK((no_area.height == 759));
    const auto negative = FitWindowToArea(1296, 759, -5, 480);
    CHECK((negative.width == 1296));
    CHECK((negative.height == 759));
}

TEST_CASE("A fitted window is never smaller than 1x1", "[lichii_cmd][display]") {
    const auto tiny = FitWindowToArea(1296, 759, 1, 1);
    CHECK((tiny.width >= 1));
    CHECK((tiny.height >= 1));
    const auto thin = FitWindowToArea(4000, 10, 100, 1000);
    CHECK((thin.width == 100));
    CHECK((thin.height >= 1));
}
