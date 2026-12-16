// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <future>
#include <mutex>
#include <thread>
#include "input_common/helpers/joycon2link_wire.h"
#include "input_common/input_engine.h"

namespace InputCommon {

void NotifyJoyCon2LinkLayout(bool split);

// True while JoyCon2Link Direct has its reader listening for reports. False when Direct is off or
// its socket could not be set up (for example the port is taken), so SDL keeps the Joy-Con 2 hands.
bool JoyCon2LinkDirectListening();

class JoyCon2Link final : public InputEngine {
public:
    explicit JoyCon2Link(std::string engine);
    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const Common::ParamPackage& params) override;
    AnalogMapping GetAnalogMappingForDevice(const Common::ParamPackage& params) override;
    MotionMapping GetMotionMappingForDevice(const Common::ParamPackage& params) override;
    Common::Input::ButtonNames GetUIName(const Common::ParamPackage& params) const override;
    Common::Input::DriverResult SetVibration(
        const PadIdentifier& identifier,
        const Common::Input::VibrationStatus& vibration) override;
    bool IsVibrationEnabled(const PadIdentifier& identifier) override;
    bool HoldsVibration(const PadIdentifier& identifier,
                        Common::Input::VibrationSide side) override;

private:
    void Run(std::stop_token stop, std::promise<bool>& listening);
    Common::ParamPackage Binding(int side) const;
    // Latest rumble per hand, the stronger of each emulated side on each band (as SDL does).
    JoyCon2LinkWire::Rumble DesiredRumble(int side);
    // Forget every cached vibration (vibration or Direct turned off).
    void ClearRumble();
    // Forget one hand's cached vibration (that hand disconnected or timed out).
    void ClearHandRumble(int side);

    std::mutex rumble_mutex;
    // [hand][emulated side: 0 = left or both, 1 = right or both]
    std::array<std::array<JoyCon2LinkWire::Rumble, 2>, 2> rumble_sides{};

    std::atomic<bool> available{};
    std::jthread reader;
};

} // namespace InputCommon
