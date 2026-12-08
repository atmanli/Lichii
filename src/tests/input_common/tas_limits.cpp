// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "input_common/drivers/tas_limits.h"

namespace InputCommon::TasInput {

TEST_CASE("TAS frame jump limit", "[input_common]") {
    CHECK(IsTasFrameJumpAllowed(0, 0));
    CHECK(IsTasFrameJumpAllowed(0, 60));
    CHECK(IsTasFrameJumpAllowed(100, 50));
    CHECK(IsTasFrameJumpAllowed(0, MaxTasFrames));
    CHECK_FALSE(IsTasFrameJumpAllowed(0, MaxTasFrames + 1));
    CHECK_FALSE(IsTasFrameJumpAllowed(0, 2000000000));
    CHECK_FALSE(IsTasFrameJumpAllowed(10, 10 + MaxTasFrames + 1));
}

} // namespace InputCommon::TasInput
