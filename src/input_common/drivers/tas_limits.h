// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace InputCommon::TasInput {

/// Largest frame number a TAS script may jump to (about 6 days at 60 fps).
inline constexpr long long MaxTasFrames = 1LL << 25;

/// Whether a script line that jumps from frame_no to num_frames is acceptable. The limit is on
/// the frame number itself, so several jumps can't add up past it. A line that jumps backwards
/// pads nothing and is always accepted.
constexpr bool IsTasFrameJumpAllowed(long long frame_no, long long num_frames) {
    return num_frames <= frame_no || num_frames <= MaxTasFrames;
}

} // namespace InputCommon::TasInput
