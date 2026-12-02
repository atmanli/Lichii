// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace EmuWindow {

// Whether a --display <index> launch option names a connected display. When it does, that
// display is the target; when it does not, the caller falls back to the primary display and
// logs the fallback. A negative index means the option was not given, and the caller skips
// window placement entirely.
inline bool DisplayTargetInRange(int requested, int display_count) {
    return requested >= 0 && requested < display_count;
}

} // namespace EmuWindow
