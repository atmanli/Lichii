// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <thread>
#include "input_common/input_engine.h"

namespace InputCommon {

class JoyCon2Link final : public InputEngine {
public:
    explicit JoyCon2Link(std::string engine);
    std::vector<Common::ParamPackage> GetInputDevices() const override;
    ButtonMapping GetButtonMappingForDevice(const Common::ParamPackage& params) override;
    AnalogMapping GetAnalogMappingForDevice(const Common::ParamPackage& params) override;
    MotionMapping GetMotionMappingForDevice(const Common::ParamPackage& params) override;

private:
    void Run(std::stop_token stop);
    Common::ParamPackage Binding(int side) const;

    std::atomic<bool> available{};
    std::jthread reader;
};

} // namespace InputCommon