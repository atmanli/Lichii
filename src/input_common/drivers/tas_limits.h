// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace InputCommon::TasInput {

/// Largest number of frames a single TAS script line may pad (about 5 days at 60 fps).
inline constexpr long long MaxTasFrames = 1LL << 25;

/// Whether a script line that jumps from frame_no to num_frames is acceptable. A line that
/// jumps backwards pads nothing and is always accepted.
constexpr bool IsTasFrameJumpAllowed(long long frame_no, long long num_frames) {
    return num_frames <= frame_no || num_frames - frame_no <= MaxTasFrames;
}

} // namespace InputCommon::TasInput
