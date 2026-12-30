// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

#include <SDL3/SDL_gamepad.h>

#include "common/common_types.h"
#include "input_common/input_engine.h"

namespace InputCommon::SteamInputGyro {

constexpr u16 ValveVendorId = 0x28DE;
constexpr u16 SteamVirtualGamepadProductId = 0x11FF;
constexpr u16 SonyVendorId = 0x054C;
constexpr u16 NintendoVendorId = 0x057E;

constexpr f32 GravityConstant = 9.80665f;

/// Motion sample in SDL3's sensor coordinate frame:
/// accel in m/s^2 (+X right, +Y up, +Z toward user),
/// gyro in rad/s (+X pitch up, +Y yaw left, +Z roll CCW).
struct SteamGyroSample {
    std::array<f32, 3> accel{};
    std::array<f32, 3> gyro{};
    u64 timestamp_ns{};
};

enum class ControllerProtocol : u8 {
    None,
    DualSense,
    DualShock4,
    SteamDeck,
    SteamController,
    SteamControllerTriton,
    SwitchPro,
    SwitchJoyConLeft,
    SwitchJoyConRight,
};

struct SonyImuCalibration {
    std::array<f32, 3> gyro_bias{};
    std::array<f32, 3> gyro_scale{};
    std::array<f32, 3> accel_bias{};
    std::array<f32, 3> accel_scale{};
};

struct SteamGyroParserState {
    bool has_hw_timestamp{};
    u32 last_hw_timestamp_u32{};
    u16 last_hw_timestamp_u16{};
    u64 timestamp_ns{};
    std::size_t consecutive_zero_imu_reports{};
};

/// Returns the default uncalibrated Sony IMU scale and zero bias parameters.
SonyImuCalibration DefaultSonyImuCalibration();

/// Converts an SDL3-frame sample and delta timestamp (in microseconds) to BasicMotion,
/// matching SDLJoystick::UpdateMotion.
BasicMotion ToBasicMotion(const SteamGyroSample& sample, u64 delta_us);

/// Returns true when the gamepad metadata indicates a Steam Input virtual gamepad.
bool IsSteamVirtualGamepad(u64 steam_handle, u16 vendor_id, u16 product_id);

/// Identifies the physical HID protocol from SteamVirtualGamepadInfo metadata.
ControllerProtocol ClassifyController(u16 vendor_id, u16 product_id, SDL_GamepadType gamepad_type);

/// Parses Sony DualSense feature report 0x05 IMU calibration data.
/// Invalid or zero-denominator axes keep their default scale and bias.
SonyImuCalibration ParseDualSenseCalibration(std::span<const u8> report);

/// Parses Sony DualShock 4 feature report 0x02 (USB / dongle) or 0x05 (Bluetooth) IMU calibration
/// data. Direct USB 0x02 reports interleave plus/minus pairs, while Bluetooth 0x05 and the 0x0BA0
/// USB wireless dongle (which also uses report ID 0x02) group all plus values before minus values.
/// Invalid or zero-denominator axes keep their default scale and bias.
SonyImuCalibration ParseDualShock4Calibration(std::span<const u8> report, bool is_bluetooth,
                                              bool use_grouped_layout);

/// Parses a raw HID input report for the given controller protocol.
/// Writes up to 3 chronological samples into out_samples and returns the sample count.
std::size_t ParseHidReport(ControllerProtocol protocol, std::span<const u8> report,
                           u64 host_timestamp_ns, const SonyImuCalibration& sony_cal,
                           SteamGyroParserState& state, std::array<SteamGyroSample, 3>& out_samples);

/// Builds Valve's SETTING_IMU_MODE = 0x18 feature report (65 bytes including report ID 0x00).
std::array<u8, 65> BuildValveEnableImuFeatureReport();

/// Builds a Nintendo Switch output report 0x01 carrying neutral rumble and subcommand 0x40 0x01
/// (ENABLE_IMU) to wake IMU reporting on Switch Pro and Joy-Con controllers.
std::array<u8, 49> BuildSwitchEnableImuReport(u8 packet_counter);

/// Returns true when a HID report descriptor begins with a Generic Desktop Mouse or Keyboard
/// usage, used to skip Valve lizard-mode interfaces.
bool IsGenericDesktopKeyboardOrMouseDescriptor(std::span<const u8> desc);

/// Converts a Linux evdev INPUT_PROP_ACCELEROMETER sample into SDL3's sensor frame.
/// Returns std::nullopt when all raw readings are zero.
std::optional<SteamGyroSample> ConvertEvdevImuSample(u16 vendor_id, u16 product_id,
                                                     const std::array<s32, 3>& raw_accel,
                                                     const std::array<s32, 3>& accel_res,
                                                     const std::array<s32, 3>& raw_gyro,
                                                     const std::array<s32, 3>& gyro_res,
                                                     u64 timestamp_ns);

/// Candidate physical IMU device used for instance correlation and ambiguity rejection.
struct CandidateDevice {
    std::string path;
    std::string physical_key;
    std::string unique_id;
    ControllerProtocol protocol{ControllerProtocol::None};
    bool claimed{};
    bool accessible{true};
};

/// Lowercases ASCII alphanumerics and strips ':', '-', '_', and whitespace.
std::string NormalizeDeviceIdentifier(std::string_view raw);

/// Returns true when a physical device's unique ID matches the target's serial or Steam handle
/// (including byte-reversed 48-bit Bluetooth MAC encodings).
bool MatchesPhysicalInstance(u64 steam_handle, std::string_view target_serial,
                             std::string_view device_unique_id);

/// Extracts VID and PID from a lowercase Windows HID device interface path (USB `vid_`/`pid_` or
/// Bluetooth `vid&`/`pid&` forms).
bool ParseWinHidPathIds(std::string_view lower_path, u16& out_vid, u16& out_pid);

} // namespace InputCommon::SteamInputGyro

namespace InputCommon {

/// Passive sideband IMU reader for controllers wrapped by a Steam Virtual Gamepad.
class SteamInputGyroReader {
public:
    struct Target {
        u16 vendor_id{};
        u16 product_id{};
        SDL_GamepadType gamepad_type{SDL_GAMEPAD_TYPE_UNKNOWN};
        bool allow_unmatched_fallback{};
        u64 steam_handle{};
        std::string serial;

        friend bool operator==(const Target&, const Target&) = default;
    };

    using SampleCallback = std::function<void(const SteamInputGyro::SteamGyroSample&)>;

    SteamInputGyroReader() = default;
    ~SteamInputGyroReader();

    SteamInputGyroReader(const SteamInputGyroReader&) = delete;
    SteamInputGyroReader& operator=(const SteamInputGyroReader&) = delete;
    SteamInputGyroReader(SteamInputGyroReader&&) = delete;
    SteamInputGyroReader& operator=(SteamInputGyroReader&&) = delete;

    /// Starts reading IMU packets for the target controller.
    /// Returns false without spawning a thread when no compatible IMU source exists.
    bool Start(const Target& target, SampleCallback callback);

    /// Signals the background reader thread to exit without blocking.
    void RequestStop();

    /// Signals the reader thread to exit and joins it.
    void Stop();

    bool IsAttached() const {
        return attached.load(std::memory_order_acquire);
    }

    bool IsActiveFor(const Target& target) const {
        return running.load(std::memory_order_acquire) &&
               !stop_requested.load(std::memory_order_acquire) && CurrentTarget() == target;
    }

    Target CurrentTarget() const {
        std::scoped_lock lock{target_mutex};
        return current_target;
    }

private:
    void Run(Target target, SampleCallback callback);

    mutable std::mutex target_mutex;
    Target current_target{};

    std::atomic<bool> stop_requested{false};
    std::atomic<bool> attached{false};
    std::atomic<bool> running{false};

#ifdef _WIN32
    std::mutex stop_event_mutex;
    void* stop_event{};
#endif

    std::thread worker;
};

namespace SteamInputGyro {

/// Selects a single unambiguous physical candidate for target.
/// Returns std::nullopt when no candidate is usable or when multiple physical devices are ambiguous.
std::optional<std::size_t> SelectPhysicalCandidate(const SteamInputGyroReader::Target& target,
                                                   std::span<const CandidateDevice> candidates);

} // namespace SteamInputGyro

} // namespace InputCommon
