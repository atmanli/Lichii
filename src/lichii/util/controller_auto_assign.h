// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace Core::HID {
class HIDCore;
}

namespace InputCommon {
class InputSubsystem;
}

/// Persistent state for AutoAssignController across periodic scans.
struct AutoAssignState {
    std::string last_key;
    std::string motion_reconciled_device;
};

/// Binds Player 1 to the only connected controller when its own mapping points at another one
/// and no other connected player uses that controller.
void AutoAssignController(Core::HID::HIDCore& hid_core,
                          InputCommon::InputSubsystem& input_subsystem, AutoAssignState& state);
