// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Common {
class ParamPackage;
}

namespace Common::Input {
struct CallbackStatus;
enum class BatteryLevel : u32;
using BatteryStatus = BatteryLevel;
struct AnalogStatus;
struct ButtonStatus;
struct MotionStatus;
struct StickStatus;
struct TouchStatus;
struct TriggerStatus;
}; // namespace Common::Input

namespace Core::HID {

/**
 * Converts raw input data into a valid battery status.
 *
 * @param callback Supported callbacks: Analog, Battery, Trigger.
 * @return A valid BatteryStatus object.
 */
Common::Input::BatteryStatus TransformToBattery(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid button status. Applies invert properties to the output.
 *
 * @param callback Supported callbacks: Analog, Button, Trigger.
 * @return A valid TouchStatus object.
 */
Common::Input::ButtonStatus TransformToButton(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid motion status.
 *
 * @param callback Supported callbacks: Motion.
 * @return A valid TouchStatus object.
 */
Common::Input::MotionStatus TransformToMotion(const Common::Input::CallbackStatus& callback);

/**
 * Whether a motion status (as TransformToMotion returns it) is an all-zero report: the sanitized
 * raw value (offset removed, non-normal values made 0) of every acceleration and gyro axis is
 * exactly zero. From a source with an accelerometer this is no reading but no motion: a driver
 * sends it when it resets a device's input (a disconnected or timed-out device) or when a
 * device's report carries no motion. A real accelerometer measures gravity at rest and reads
 * exactly 0.0f on all three axes at once only in free fall (SDL already drops such reports as
 * invalid). Gyro-only sources have no accelerometer, though: they report zero acceleration
 * always, and an all-zero report whenever they stop turning (see IsGyroOnlyMotion).
 */
bool IsAllZeroMotion(const Common::Input::MotionStatus& status);

/**
 * Whether a motion mapping selects a gyro-only source, one with no accelerometer: axes used as
 * motion (axis_x, axis_y and axis_z with no "motion" key, which the input factory builds as an
 * InputFromAxisMotion), or mouse motion (the mouse engine with a "motion" key, as the input
 * mapping writes it; its acceleration is always zero).
 * Every other motion source has an accelerometer, never reports all zero (a key motion), or
 * carries no motion at all, so it reads at rest: a mapping with only one or two axes is built as
 * an analog or stick device, and one with a battery, color, camera, nfc or button key as that
 * device (with a button and axes, a trigger or touch device), whatever its engine or axes. Their
 * reports convert to all-zero motion.
 */
bool IsGyroOnlyMotion(const Common::ParamPackage& params);

/**
 * Which device and input a motion mapping selects: its engine, the pad (guid, port, pad) and the
 * input on it (motion sensor, axes, button, key or hat). Two mappings with the same identity
 * load the same device; they differ at most in how its values are tuned (threshold, deadzone,
 * range, offset, inversion, toggle, turbo) or labelled (display). A missing engine, guid, port or
 * pad counts as the factory's default for it ("null", none, 0, 0).
 */
std::string MotionDeviceIdentity(const Common::ParamPackage& params);

/**
 * Converts raw input data into a valid stick status. Applies offset, deadzone, range and invert
 * properties to the output.
 *
 * @param callback Supported callbacks: Stick.
 * @return A valid StickStatus object.
 */
Common::Input::StickStatus TransformToStick(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid touch status.
 *
 * @param callback Supported callbacks: Touch.
 * @return A valid TouchStatus object.
 */
Common::Input::TouchStatus TransformToTouch(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid trigger status. Applies offset, deadzone, range and
 * invert properties to the output. Button status uses the threshold property if necessary.
 *
 * @param callback Supported callbacks: Analog, Button, Trigger.
 * @return A valid TriggerStatus object.
 */
Common::Input::TriggerStatus TransformToTrigger(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid analog status. Applies offset, deadzone, range and
 * invert properties to the output.
 *
 * @param callback Supported callbacks: Analog.
 * @return A valid AnalogStatus object.
 */
Common::Input::AnalogStatus TransformToAnalog(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid camera status.
 *
 * @param callback Supported callbacks: Camera.
 * @return A valid CameraObject object.
 */
Common::Input::CameraStatus TransformToCamera(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid nfc status.
 *
 * @param callback Supported callbacks: Nfc.
 * @return A valid data tag vector.
 */
Common::Input::NfcStatus TransformToNfc(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw input data into a valid color status.
 *
 * @param callback Supported callbacks: Color.
 * @return A valid Color object.
 */
Common::Input::BodyColorStatus TransformToColor(const Common::Input::CallbackStatus& callback);

/**
 * Converts raw analog data into a valid analog value
 * @param analog An analog object containing raw data and properties
 * @param clamp_value determines if the value needs to be clamped between -1.0f and 1.0f.
 */
void SanitizeAnalog(Common::Input::AnalogStatus& analog, bool clamp_value);

/**
 * Converts raw stick data into a valid stick value
 * @param analog_x raw analog data and properties for the x-axis
 * @param analog_y raw analog data and properties for the y-axis
 * @param clamp_value bool that determines if the value needs to be clamped into the unit circle.
 */
void SanitizeStick(Common::Input::AnalogStatus& analog_x, Common::Input::AnalogStatus& analog_y,
                   bool clamp_value);

} // namespace Core::HID
