// SPDX-FileCopyrightText: 2026 Fritchii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <exception>
#include <winmotion/winmotion.hpp>

#include "common/logging.h"
#include "common/settings_input.h"
#include "common/thread.h"
#include "input_common/drivers/windows_motion.h"

namespace InputCommon {

WindowsMotion::WindowsMotion(std::string input_engine_) : InputEngine(std::move(input_engine_)) {
    PreSetController(identifier);
    PreSetMotion(identifier, 0);
    worker = std::jthread{[this](std::stop_token stop_token) { Run(stop_token); }};
}

WindowsMotion::~WindowsMotion() {
    worker.request_stop();
    wait_condition.notify_all();
    if (worker.joinable()) {
        worker.join();
    }
}

bool WindowsMotion::IsAvailable() const {
    return available.load(std::memory_order_relaxed);
}

std::vector<Common::ParamPackage> WindowsMotion::GetInputDevices() const {
    if (!IsAvailable()) {
        return {};
    }
    Common::ParamPackage params;
    params.Set("engine", GetEngineName());
    params.Set("display", "Built-in Windows motion (WinMotion)");
    params.Set("guid", identifier.guid.RawString());
    params.Set("port", 0);
    params.Set("pad", 0);
    params.Set("motion_only", true);
    return {params};
}

MotionMapping WindowsMotion::GetMotionMappingForDevice(const Common::ParamPackage& params) {
    if (params.Get("engine", "") != GetEngineName()) {
        return {};
    }
    Common::ParamPackage motion;
    motion.Set("engine", GetEngineName());
    motion.Set("guid", identifier.guid.RawString());
    motion.Set("port", 0);
    motion.Set("pad", 0);
    motion.Set("motion", 0);
    return {{Settings::NativeMotion::MotionLeft, motion},
            {Settings::NativeMotion::MotionRight, motion}};
}

Common::Input::ButtonNames WindowsMotion::GetUIName(const Common::ParamPackage& params) const {
    return params.Has("motion") ? Common::Input::ButtonNames::Engine
                                : Common::Input::ButtonNames::Invalid;
}

bool WindowsMotion::WaitUntil(std::stop_token stop_token,
                              std::chrono::steady_clock::time_point deadline) {
    std::unique_lock lock{wait_mutex};
    wait_condition.wait_until(lock, stop_token, deadline, [] { return false; });
    return !stop_token.stop_requested();
}

void WindowsMotion::ClearMotion() {
    // The dedicated controller has only a motion input. Reset bypasses configuration's
    // sample-storage gate and notifies bound inputs without generating a mapping gesture.
    ResetControllerInput(identifier);
    available.store(false, std::memory_order_relaxed);
}

void WindowsMotion::Run(std::stop_token stop_token) {
    using namespace std::chrono_literals;
    using Clock = winmotion::Clock;
    Common::SetCurrentThreadName("NativeMotion");
    try {
        winmotion::Reader reader;
        reader.start();
        auto status = winmotion::Status::stopped;
        auto last = Clock::time_point{};
        std::uint64_t session = 0;
        while (!stop_token.stop_requested()) {
            const auto frame = reader.snapshot();
            if (frame.status != status && frame.status != winmotion::Status::discovering) {
                if (frame.status == winmotion::Status::error) {
                    LOG_WARNING(Input, "WinMotion sensor error (HRESULT 0x{:08X})",
                                frame.hresult);
                } else {
                    LOG_INFO(Input, "WinMotion: {}", winmotion::status_name(frame.status));
                }
                status = frame.status;
            }
            auto interval = 100ms;
            // A quiet gyro is not necessarily disconnected: WinMotion zeroes stale gyro
            // readings but retains gravity. Preserve that idle behavior and resume on reports.
            if (frame.status == winmotion::Status::ready && frame.has_pair()) {
                const auto now = Clock::now();
                interval = std::chrono::milliseconds{std::clamp(
                    std::max(frame.gyro.configured_interval_ms, frame.accel.configured_interval_ms),
                    10u, 100u)};
                const auto sample = winmotion::lichii_axes(frame);
                const auto delta = winmotion::publication_delta_us(
                    frame.session == session ? now - last : interval, interval);
                last = now;
                session = frame.session;
                SetMotion(identifier, 0,
                          BasicMotion{.gyro_x = sample.turns_per_second[0],
                                      .gyro_y = sample.turns_per_second[1],
                                      .gyro_z = sample.turns_per_second[2],
                                      .accel_x = sample.acceleration[0],
                                      .accel_y = sample.acceleration[1],
                                      .accel_z = sample.acceleration[2],
                                      .delta_timestamp = delta});
                available.store(true, std::memory_order_relaxed);
                if (!WaitUntil(stop_token, now + interval)) break;
            } else {
                if (IsAvailable()) ClearMotion();
                session = 0;
                if (!WaitUntil(stop_token, Clock::now() + interval)) break;
            }
        }
    } catch (const std::exception& e) {
        LOG_ERROR(Input, "WinMotion driver failed: {}", e.what());
    }
    ClearMotion();
}

} // namespace InputCommon
