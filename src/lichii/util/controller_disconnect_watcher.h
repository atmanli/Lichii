// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <vector>

namespace Common {
class ParamPackage;
}

namespace Core::HID {
class HIDCore;
}

/// Tells when a controller that a connected player uses goes away.
class ControllerDisconnectWatcher {
public:
    /// Takes the devices that are connected now. Returns true once after a player's controller has
    /// gone away, the saved one or the one that stands in for it. While the game can't pause, the
    /// loss is kept for a later call.
    bool Update(const std::vector<Common::ParamPackage>& devices,
                const Core::HID::HIDCore& hid_core, bool can_pause);

    /// Forgets the previous calls.
    void Reset();

private:
    std::vector<std::string> controllers_in_use;
    bool lost{};
};
