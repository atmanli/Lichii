// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <numbers>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "input_common/helpers/steam_input_gyro.h"

namespace {

using Catch::Approx;
using namespace InputCommon::SteamInputGyro;

void WriteS16LE(std::span<u8> buf, std::size_t offset, s16 value) {
    const u16 u = static_cast<u16>(value);
    buf[offset] = static_cast<u8>(u & 0xFF);
    buf[offset + 1] = static_cast<u8>((u >> 8) & 0xFF);
}

void WriteU16LE(std::span<u8> buf, std::size_t offset, u16 value) {
    buf[offset] = static_cast<u8>(value & 0xFF);
    buf[offset + 1] = static_cast<u8>((value >> 8) & 0xFF);
}

void WriteU32LE(std::span<u8> buf, std::size_t offset, u32 value) {
    buf[offset] = static_cast<u8>(value & 0xFF);
    buf[offset + 1] = static_cast<u8>((value >> 8) & 0xFF);
    buf[offset + 2] = static_cast<u8>((value >> 16) & 0xFF);
    buf[offset + 3] = static_cast<u8>((value >> 24) & 0xFF);
}

constexpr f32 DegToRad = std::numbers::pi_v<f32> / 180.0f;
constexpr f32 TwoPi = std::numbers::pi_v<f32> * 2.0f;

} // namespace

TEST_CASE("Steam Input virtual gamepad detection and classification", "[input_common]") {
    CHECK(IsSteamVirtualGamepad(1234, 0x054C, 0x0CE6));
    CHECK(IsSteamVirtualGamepad(0, ValveVendorId, SteamVirtualGamepadProductId));
    CHECK_FALSE(IsSteamVirtualGamepad(0, 0x054C, 0x0CE6));
    CHECK_FALSE(IsSteamVirtualGamepad(0, 0x045E, 0x028E));

    CHECK(ClassifyController(SonyVendorId, 0x0CE6, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::DualSense);
    CHECK(ClassifyController(SonyVendorId, 0x0DF2, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::DualSense);
    CHECK(ClassifyController(SonyVendorId, 0x05C4, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::DualShock4);
    CHECK(ClassifyController(SonyVendorId, 0x09CC, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::DualShock4);
    CHECK(ClassifyController(SonyVendorId, 0x0BA0, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::DualShock4);

    CHECK(ClassifyController(ValveVendorId, 0x1205, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamDeck);
    CHECK(ClassifyController(ValveVendorId, 0x1102, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamController);
    CHECK(ClassifyController(ValveVendorId, 0x1142, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamController);
    // BLE Steam Controller (0x1106) uses fragmented 0x03 GATT reports and is not classified until
    // reassembly is supported.
    CHECK(ClassifyController(ValveVendorId, 0x1106, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::None);
    CHECK(ClassifyController(ValveVendorId, 0x1302, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamControllerTriton);
    CHECK(ClassifyController(ValveVendorId, 0x1303, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamControllerTriton);
    CHECK(ClassifyController(ValveVendorId, 0x1304, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamControllerTriton);
    CHECK(ClassifyController(ValveVendorId, 0x1305, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SteamControllerTriton);

    CHECK(ClassifyController(NintendoVendorId, 0x2009, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SwitchPro);
    CHECK(ClassifyController(NintendoVendorId, 0x2006, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SwitchJoyConLeft);
    CHECK(ClassifyController(NintendoVendorId, 0x2007, SDL_GAMEPAD_TYPE_UNKNOWN) ==
          ControllerProtocol::SwitchJoyConRight);

    // Fallback by SDL_GamepadType.
    CHECK(ClassifyController(0x1234, 0x5678, SDL_GAMEPAD_TYPE_PS5) ==
          ControllerProtocol::DualSense);
    CHECK(ClassifyController(0x1234, 0x5678, SDL_GAMEPAD_TYPE_PS4) ==
          ControllerProtocol::DualShock4);
    CHECK(ClassifyController(0x1234, 0x5678, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO) ==
          ControllerProtocol::SwitchPro);
    CHECK(ClassifyController(0x1234, 0x5678, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT) ==
          ControllerProtocol::SwitchJoyConLeft);
    CHECK(ClassifyController(0x1234, 0x5678, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT) ==
          ControllerProtocol::SwitchJoyConRight);

    // Xbox and unknown controllers return None.
    CHECK(ClassifyController(0x045E, 0x028E, SDL_GAMEPAD_TYPE_XBOX360) ==
          ControllerProtocol::None);
    CHECK(ClassifyController(0x045E, 0x0B12, SDL_GAMEPAD_TYPE_XBOXONE) ==
          ControllerProtocol::None);
}

TEST_CASE("ToBasicMotion matches SDLJoystick::UpdateMotion", "[input_common]") {
    const SteamGyroSample sample{
        .accel = {GravityConstant * 1.0f, GravityConstant * 2.0f, GravityConstant * 3.0f},
        .gyro = {TwoPi * 0.5f, TwoPi * 1.0f, TwoPi * 1.5f},
        .timestamp_ns = 123456789,
    };
    const BasicMotion motion = ToBasicMotion(sample, 4000);
    CHECK(motion.accel_x == Approx(-1.0f));
    CHECK(motion.accel_y == Approx(3.0f));
    CHECK(motion.accel_z == Approx(-2.0f));
    CHECK(motion.gyro_x == Approx(0.5f));
    CHECK(motion.gyro_y == Approx(-1.5f));
    CHECK(motion.gyro_z == Approx(1.0f));
    CHECK(motion.delta_timestamp == 4000);
}

TEST_CASE("DualSense USB/BT parsing, timestamp wraparound, and calibration", "[input_common]") {
    std::array<u8, 41> cal_buf{};
    cal_buf[0] = 0x05;
    WriteS16LE(cal_buf, 1, 10);    // gyro pitch bias
    WriteS16LE(cal_buf, 3, -20);   // gyro yaw bias
    WriteS16LE(cal_buf, 5, 30);    // gyro roll bias
    WriteS16LE(cal_buf, 7, 1010);  // pitch plus
    WriteS16LE(cal_buf, 9, -990);  // pitch minus (denom 2000)
    WriteS16LE(cal_buf, 11, 980);  // yaw plus
    WriteS16LE(cal_buf, 13, -1020);// yaw minus (denom 2000)
    WriteS16LE(cal_buf, 15, 1030); // roll plus
    WriteS16LE(cal_buf, 17, -970); // roll minus (denom 2000)
    WriteS16LE(cal_buf, 19, 100);  // speed plus
    WriteS16LE(cal_buf, 21, 100);  // speed minus (speed_2x = 200)
    WriteS16LE(cal_buf, 23, 8192); // acc x plus
    WriteS16LE(cal_buf, 25, -8192);// acc x minus
    WriteS16LE(cal_buf, 27, 8192); // acc y plus
    WriteS16LE(cal_buf, 29, -8192);// acc y minus
    WriteS16LE(cal_buf, 31, 8292); // acc z plus
    WriteS16LE(cal_buf, 33, -8092);// acc z minus (bias 100, range 16384)

    const SonyImuCalibration cal = ParseDualSenseCalibration(cal_buf);
    CHECK(cal.gyro_bias[0] == Approx(10.0f));
    CHECK(cal.gyro_scale[0] == Approx(0.1f * DegToRad));
    CHECK(cal.accel_bias[2] == Approx(100.0f));
    CHECK(cal.accel_scale[2] == Approx(GravityConstant / 8192.0f));

    // Zero denominator keeps defaults safely.
    std::array<u8, 41> bad_cal{};
    bad_cal[0] = 0x05;
    const SonyImuCalibration fallback = ParseDualSenseCalibration(bad_cal);
    const SonyImuCalibration defaults = DefaultSonyImuCalibration();
    CHECK(fallback.gyro_scale[0] == Approx(defaults.gyro_scale[0]));
    CHECK(fallback.accel_scale[0] == Approx(defaults.accel_scale[0]));

    SteamGyroParserState state{};
    std::array<SteamGyroSample, 3> out{};

    // USB report 0x01 with u32 timestamp close to wrap.
    std::array<u8, 64> usb{};
    usb[0] = 0x01;
    WriteS16LE(usb, 16, 1010);  // raw gyro x -> 1000 * 0.1 deg/s = 100 deg/s
    WriteS16LE(usb, 22, 8192);  // accel x -> +1g
    WriteU32LE(usb, 28, 0xFFFFF000U);
    REQUIRE(ParseHidReport(ControllerProtocol::DualSense, usb, 1'000'000, cal, state, out) == 1);
    CHECK(out[0].gyro[0] == Approx(100.0f * DegToRad));
    CHECK(out[0].accel[0] == Approx(GravityConstant));
    CHECK(out[0].timestamp_ns == 1'000'000);

    // Wrap past 0xFFFFFFFF by 0x1000 + 3000 = 7096 ticks (~2.365333 ms at 3 MHz).
    WriteU32LE(usb, 28, 3000U);
    REQUIRE(ParseHidReport(ControllerProtocol::DualSense, usb, 5'000'000, cal, state, out) == 1);
    CHECK(out[0].timestamp_ns == 1'000'000 + (static_cast<u64>(0x1000U + 3000U) * 1000ULL / 3ULL));

    // Bluetooth report 0x31 (+1 byte offset).
    SteamGyroParserState bt_state{};
    std::array<u8, 78> bt{};
    bt[0] = 0x31;
    WriteS16LE(bt, 17, 510);   // 500 * 0.1 deg/s = 50 deg/s
    WriteS16LE(bt, 23, -8192); // -1g
    WriteU32LE(bt, 29, 123456);
    REQUIRE(ParseHidReport(ControllerProtocol::DualSense, bt, 2'000'000, cal, bt_state, out) == 1);
    CHECK(out[0].gyro[0] == Approx(50.0f * DegToRad));
    CHECK(out[0].accel[0] == Approx(-GravityConstant));
}

TEST_CASE("DualShock 4 USB/BT parsing, u16 wraparound, and calibration order", "[input_common]") {
    // Direct USB 0x02 interleaves plus/minus pairs per axis.
    std::array<u8, 37> usb_cal_buf{};
    usb_cal_buf[0] = 0x02;
    WriteS16LE(usb_cal_buf, 7, 1000);   // pitch plus
    WriteS16LE(usb_cal_buf, 9, -1000);  // pitch minus
    WriteS16LE(usb_cal_buf, 11, 2000);  // yaw plus
    WriteS16LE(usb_cal_buf, 13, -2000); // yaw minus
    WriteS16LE(usb_cal_buf, 15, 3000);  // roll plus
    WriteS16LE(usb_cal_buf, 17, -3000); // roll minus
    WriteS16LE(usb_cal_buf, 19, 100);
    WriteS16LE(usb_cal_buf, 21, 100);
    WriteS16LE(usb_cal_buf, 23, 8192);
    WriteS16LE(usb_cal_buf, 25, -8192);
    WriteS16LE(usb_cal_buf, 27, 8192);
    WriteS16LE(usb_cal_buf, 29, -8192);
    WriteS16LE(usb_cal_buf, 31, 8192);
    WriteS16LE(usb_cal_buf, 33, -8192);

    const SonyImuCalibration usb_cal = ParseDualShock4Calibration(usb_cal_buf, false, false);
    CHECK(usb_cal.gyro_scale[0] == Approx((200.0f / 2000.0f) * DegToRad));
    CHECK(usb_cal.gyro_scale[1] == Approx((200.0f / 4000.0f) * DegToRad));
    CHECK(usb_cal.gyro_scale[2] == Approx((200.0f / 6000.0f) * DegToRad));

    // Bluetooth 0x05 groups all plus values before all minus values.
    std::array<u8, 41> bt_cal_buf{};
    bt_cal_buf[0] = 0x05;
    WriteS16LE(bt_cal_buf, 7, 1000);
    WriteS16LE(bt_cal_buf, 9, 2000);
    WriteS16LE(bt_cal_buf, 11, 3000);
    WriteS16LE(bt_cal_buf, 13, -1000);
    WriteS16LE(bt_cal_buf, 15, -2000);
    WriteS16LE(bt_cal_buf, 17, -3000);
    WriteS16LE(bt_cal_buf, 19, 100);
    WriteS16LE(bt_cal_buf, 21, 100);
    WriteS16LE(bt_cal_buf, 23, 8192);
    WriteS16LE(bt_cal_buf, 25, -8192);
    WriteS16LE(bt_cal_buf, 27, 8192);
    WriteS16LE(bt_cal_buf, 29, -8192);
    WriteS16LE(bt_cal_buf, 31, 8192);
    WriteS16LE(bt_cal_buf, 33, -8192);

    const SonyImuCalibration bt_cal = ParseDualShock4Calibration(bt_cal_buf, true, true);
    CHECK(bt_cal.gyro_scale[0] == Approx(usb_cal.gyro_scale[0]));
    CHECK(bt_cal.gyro_scale[1] == Approx(usb_cal.gyro_scale[1]));
    CHECK(bt_cal.gyro_scale[2] == Approx(usb_cal.gyro_scale[2]));

    // 0x0BA0 wireless dongle uses report ID 0x02 with the grouped Bluetooth layout.
    std::array<u8, 37> dongle_cal_buf{};
    std::memcpy(dongle_cal_buf.data(), bt_cal_buf.data(), dongle_cal_buf.size());
    dongle_cal_buf[0] = 0x02;
    const SonyImuCalibration dongle_cal = ParseDualShock4Calibration(dongle_cal_buf, false, true);
    CHECK(dongle_cal.gyro_scale[0] == Approx(usb_cal.gyro_scale[0]));
    CHECK(dongle_cal.gyro_scale[1] == Approx(usb_cal.gyro_scale[1]));
    CHECK(dongle_cal.gyro_scale[2] == Approx(usb_cal.gyro_scale[2]));

    SteamGyroParserState state{};
    std::array<SteamGyroSample, 3> out{};
    std::array<u8, 64> usb{};
    usb[0] = 0x01;
    WriteU16LE(usb, 10, 0xFFF0);
    WriteS16LE(usb, 13, 1000);
    WriteS16LE(usb, 19, 8192);
    REQUIRE(ParseHidReport(ControllerProtocol::DualShock4, usb, 500'000, usb_cal, state, out) ==
            1);
    CHECK(out[0].gyro[0] == Approx(100.0f * DegToRad));
    CHECK(out[0].accel[0] == Approx(GravityConstant));

    WriteU16LE(usb, 10, 0x0010); // delta = 0x20 = 32 ticks
    REQUIRE(ParseHidReport(ControllerProtocol::DualShock4, usb, 999'999, usb_cal, state, out) ==
            1);
    CHECK(out[0].timestamp_ns == 500'000 + (32ULL * 16000ULL / 3ULL));

    SteamGyroParserState bt_state{};
    std::array<u8, 78> bt{};
    bt[0] = 0x11;
    WriteU16LE(bt, 12, 100);
    WriteS16LE(bt, 15, 2000);
    WriteS16LE(bt, 21, -8192);
    REQUIRE(ParseHidReport(ControllerProtocol::DualShock4, bt, 700'000, bt_cal, bt_state, out) ==
            1);
    CHECK(out[0].gyro[0] == Approx(200.0f * DegToRad));
    CHECK(out[0].accel[0] == Approx(-GravityConstant));
}

TEST_CASE("Valve Steam Deck, Steam Controller, and Triton parsing", "[input_common]") {
    const auto wake = BuildValveEnableImuFeatureReport();
    CHECK(wake[0] == 0x00);
    CHECK(wake[1] == 0x87);
    CHECK(wake[2] == 0x03);
    CHECK(wake[3] == 0x30);
    CHECK(wake[4] == 0x18);
    CHECK(wake[5] == 0x00);

    const SonyImuCalibration unused{};
    SteamGyroParserState state{};
    std::array<SteamGyroSample, 3> out{};

    // Steam Deck 64-byte report: accel {16384, -8192, 4096} -> SDL {X, Z, -Y}.
    std::array<u8, 64> deck{};
    deck[0] = 0x01;
    deck[1] = 0x00;
    deck[2] = 0x09;
    deck[3] = 0x40;
    WriteS16LE(deck, 24, 16384);
    WriteS16LE(deck, 26, -8192);
    WriteS16LE(deck, 28, 4096);
    WriteS16LE(deck, 30, 16384);
    WriteS16LE(deck, 32, -8192);
    WriteS16LE(deck, 34, 4096);
    REQUIRE(ParseHidReport(ControllerProtocol::SteamDeck, deck, 1000, unused, state, out) == 1);
    CHECK(out[0].accel[0] == Approx(GravityConstant));
    CHECK(out[0].accel[1] == Approx(0.25f * GravityConstant));
    CHECK(out[0].accel[2] == Approx(0.5f * GravityConstant));
    CHECK(out[0].gyro[0] == Approx(1000.0f * DegToRad));
    CHECK(out[0].gyro[1] == Approx(250.0f * DegToRad));
    CHECK(out[0].gyro[2] == Approx(500.0f * DegToRad));

    // Steam Deck 65-byte report with leading 0x00 report ID.
    std::array<u8, 65> deck65{};
    deck65[0] = 0x00;
    std::memcpy(deck65.data() + 1, deck.data(), deck.size());
    REQUIRE(ParseHidReport(ControllerProtocol::SteamDeck, deck65, 2000, unused, state, out) == 1);
    CHECK(out[0].accel[0] == Approx(GravityConstant));

    // Zero IMU detection.
    std::array<u8, 64> zero_deck{};
    zero_deck[0] = 0x01;
    zero_deck[2] = 0x09;
    zero_deck[3] = 0x40;
    CHECK(ParseHidReport(ControllerProtocol::SteamDeck, zero_deck, 3000, unused, state, out) == 0);
    CHECK(state.consecutive_zero_imu_reports == 1);

    // Steam Controller 2015 (type 0x01).
    SteamGyroParserState sc_state{};
    std::array<u8, 64> sc{};
    sc[0] = 0x01;
    sc[1] = 0x00;
    sc[2] = 0x01;
    WriteS16LE(sc, 28, 16384);
    WriteS16LE(sc, 34, 16384);
    REQUIRE(ParseHidReport(ControllerProtocol::SteamController, sc, 4000, unused, sc_state, out) ==
            1);
    CHECK(out[0].accel[0] == Approx(GravityConstant));
    CHECK(out[0].gyro[0] == Approx(1000.0f * DegToRad));

    // Steam Controller 2026 Triton (0x42, 0x45, 0x47).
    for (const u8 id : {u8{0x42}, u8{0x45}, u8{0x47}}) {
        SteamGyroParserState triton_state{};
        std::array<u8, 54> triton{};
        triton[0] = id;
        WriteU32LE(triton, 26, 10000);
        WriteS16LE(triton, 30, 16384);
        WriteS16LE(triton, 36, -16384);
        REQUIRE(ParseHidReport(ControllerProtocol::SteamControllerTriton, triton, 5000, unused,
                               triton_state, out) == 1);
        CHECK(out[0].accel[0] == Approx(GravityConstant));
        CHECK(out[0].gyro[0] == Approx(-1000.0f * DegToRad));

        WriteU32LE(triton, 26, 14000);
        REQUIRE(ParseHidReport(ControllerProtocol::SteamControllerTriton, triton, 99999, unused,
                               triton_state, out) == 1);
        CHECK(out[0].timestamp_ns == 5000 + 4'000'000);
    }
}

TEST_CASE("Switch Pro and Joy-Con 0x30 3-sample parsing", "[input_common]") {
    const SonyImuCalibration unused{};
    std::array<u8, 49> report{};
    report[0] = 0x30;
    for (std::size_t i = 0; i < 3; ++i) {
        const std::size_t off = 13 + i * 12;
        WriteS16LE(report, off, 4096);      // ax = +1g
        WriteS16LE(report, off + 2, 8192);  // ay = +2g
        WriteS16LE(report, off + 4, -4096); // az = -1g
        WriteS16LE(report, off + 6, 15335); // gx = 936 deg/s
        WriteS16LE(report, off + 8, 0);
        WriteS16LE(report, off + 10, static_cast<s16>(i * 100));
    }

    SteamGyroParserState pro_state{};
    std::array<SteamGyroSample, 3> out{};
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, 20'000'000, unused, pro_state,
                           out) == 3);
    CHECK(out[0].timestamp_ns == 10'000'000);
    CHECK(out[1].timestamp_ns == 15'000'000);
    CHECK(out[2].timestamp_ns == 20'000'000);
    // Pro / Left Joy-Con: {-ay, az, -ax}.
    CHECK(out[0].accel[0] == Approx(-2.0f * GravityConstant));
    CHECK(out[0].accel[1] == Approx(-1.0f * GravityConstant));
    CHECK(out[0].accel[2] == Approx(-1.0f * GravityConstant));
    CHECK(out[0].gyro[2] == Approx(-936.0f * DegToRad));

    // Right Joy-Con: {ay, -az, -ax}.
    SteamGyroParserState right_state{};
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchJoyConRight, report, 20'000'000, unused,
                           right_state, out) == 3);
    CHECK(out[0].accel[0] == Approx(2.0f * GravityConstant));
    CHECK(out[0].accel[1] == Approx(1.0f * GravityConstant));
    CHECK(out[0].accel[2] == Approx(-1.0f * GravityConstant));
    CHECK(out[0].gyro[2] == Approx(-936.0f * DegToRad));
}

TEST_CASE("Switch IMU enable report and zero-IMU detection", "[input_common]") {
    const auto wake = BuildSwitchEnableImuReport(0x15);
    CHECK(wake.size() == 49);
    CHECK(wake[0] == 0x01);
    CHECK(wake[1] == 0x05);
    const std::array<u8, 8> neutral_rumble{0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40};
    for (std::size_t i = 0; i < neutral_rumble.size(); ++i) {
        CHECK(wake[2 + i] == neutral_rumble[i]);
    }
    CHECK(wake[10] == 0x40);
    CHECK(wake[11] == 0x01);
    for (std::size_t i = 12; i < wake.size(); ++i) {
        CHECK(wake[i] == 0x00);
    }

    // Matches live Steam Input capture where report 0x30 has IMU disabled (bytes 13..48 all zero).
    const SonyImuCalibration unused{};
    std::array<u8, 49> zero_switch{};
    zero_switch[0] = 0x30;
    zero_switch[1] = 0x68;
    zero_switch[2] = 0x40;
    zero_switch[6] = 0x0F;
    zero_switch[7] = 0xF8;
    zero_switch[8] = 0xFF;
    zero_switch[10] = 0x08;
    zero_switch[11] = 0x80;
    zero_switch[12] = 0x0B;

    SteamGyroParserState state{};
    std::array<SteamGyroSample, 3> out{};
    CHECK(ParseHidReport(ControllerProtocol::SwitchPro, zero_switch, 10'000'000, unused, state,
                         out) == 0);
    CHECK(state.consecutive_zero_imu_reports == 1);
    CHECK(ParseHidReport(ControllerProtocol::SwitchJoyConLeft, zero_switch, 20'000'000, unused,
                         state, out) == 0);
    CHECK(state.consecutive_zero_imu_reports == 2);
    CHECK(ParseHidReport(ControllerProtocol::SwitchJoyConRight, zero_switch, 30'000'000, unused,
                         state, out) == 0);
    CHECK(state.consecutive_zero_imu_reports == 3);

    // A subsequent valid 0x30 packet resets the counter and emits 3 samples.
    WriteS16LE(zero_switch, 13, 4096);
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, zero_switch, 40'000'000, unused, state,
                           out) == 3);
    CHECK(state.consecutive_zero_imu_reports == 0);

    // DualSense and DualShock 4 all-zero IMU payloads increment consecutive_zero_imu_reports.
    const SonyImuCalibration sony_defaults = DefaultSonyImuCalibration();
    SteamGyroParserState ds_state{};
    std::array<u8, 64> ds_zero{};
    ds_zero[0] = 0x01;
    CHECK(ParseHidReport(ControllerProtocol::DualSense, ds_zero, 1'000'000, sony_defaults, ds_state,
                         out) == 0);
    CHECK(ds_state.consecutive_zero_imu_reports == 1);
    WriteS16LE(ds_zero, 22, 8192);
    CHECK(ParseHidReport(ControllerProtocol::DualSense, ds_zero, 2'000'000, sony_defaults, ds_state,
                         out) == 1);
    CHECK(ds_state.consecutive_zero_imu_reports == 0);

    SteamGyroParserState ds4_state{};
    std::array<u8, 64> ds4_zero{};
    ds4_zero[0] = 0x01;
    CHECK(ParseHidReport(ControllerProtocol::DualShock4, ds4_zero, 1'000'000, sony_defaults,
                         ds4_state, out) == 0);
    CHECK(ds4_state.consecutive_zero_imu_reports == 1);
    WriteS16LE(ds4_zero, 13, 100);
    CHECK(ParseHidReport(ControllerProtocol::DualShock4, ds4_zero, 2'000'000, sony_defaults,
                         ds4_state, out) == 1);
    CHECK(ds4_state.consecutive_zero_imu_reports == 0);
}

TEST_CASE("Linux evdev IMU conversion handles PlayStation and Nintendo axes", "[input_common]") {
    CHECK_FALSE(
        ConvertEvdevImuSample(SonyVendorId, 0x0CE6, {0, 0, 0}, {8192, 8192, 8192}, {0, 0, 0},
                              {1024, 1024, 1024}, 1000)
            .has_value());

    const auto ps = ConvertEvdevImuSample(SonyVendorId, 0x0CE6, {8192, -8192, 0},
                                          {8192, 8192, 8192}, {1024, 0, -512},
                                          {1024, 1024, 1024}, 5000);
    REQUIRE(ps.has_value());
    CHECK(ps->accel[0] == Approx(GravityConstant));
    CHECK(ps->accel[1] == Approx(-GravityConstant));
    CHECK(ps->gyro[0] == Approx(1.0f * DegToRad));
    CHECK(ps->gyro[2] == Approx(-0.5f * DegToRad));

    const auto pro = ConvertEvdevImuSample(NintendoVendorId, 0x2009, {4096, 8192, -4096},
                                           {4096, 4096, 4096}, {16, 32, -16}, {16, 16, 16}, 6000);
    REQUIRE(pro.has_value());
    CHECK(pro->accel[0] == Approx(-2.0f * GravityConstant));
    CHECK(pro->accel[1] == Approx(-1.0f * GravityConstant));
    CHECK(pro->accel[2] == Approx(-1.0f * GravityConstant));

    // Linux hid-nintendo already negates Y and Z on right Joy-Con (0x2007), so evdev matches the
    // common normalized Nintendo transform.
    const auto right = ConvertEvdevImuSample(NintendoVendorId, 0x2007, {4096, 8192, -4096},
                                             {4096, 4096, 4096}, {16, 32, -16}, {16, 16, 16},
                                             7000);
    REQUIRE(right.has_value());
    CHECK(right->accel[0] == Approx(-2.0f * GravityConstant));
    CHECK(right->accel[1] == Approx(-1.0f * GravityConstant));
    CHECK(right->accel[2] == Approx(-1.0f * GravityConstant));
}

TEST_CASE("Switch 0x30 timestamps follow report spacing without running ahead",
          "[input_common]") {
    const SonyImuCalibration unused{};
    std::array<u8, 49> report{};
    report[0] = 0x30;
    WriteS16LE(report, 13, 4096);

    SteamGyroParserState state{};
    std::array<SteamGyroSample, 3> out{};

    // First report starts 10 ms before host arrival with 5 ms spacing.
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, 20'000'000, unused, state, out) ==
            3);
    CHECK(out[0].timestamp_ns == 10'000'000);
    CHECK(out[1].timestamp_ns == 15'000'000);
    CHECK(out[2].timestamp_ns == 20'000'000);

    // 8 ms report stream tracks host time 1:1 instead of advancing by 15 ms per report.
    u64 host_ts = 20'000'000;
    for (int i = 0; i < 5; ++i) {
        const u64 prev_ts = state.timestamp_ns;
        host_ts += 8'000'000;
        REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, host_ts, unused, state,
                               out) == 3);
        CHECK(out[0].timestamp_ns > prev_ts);
        CHECK(out[1].timestamp_ns > out[0].timestamp_ns);
        CHECK(out[2].timestamp_ns == host_ts);
    }

    // 15 ms Bluetooth report spacing yields 5 ms per sample.
    host_ts += 15'000'000;
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, host_ts, unused, state, out) ==
            3);
    CHECK(out[0].timestamp_ns == host_ts - 10'000'000);
    CHECK(out[1].timestamp_ns == host_ts - 5'000'000);
    CHECK(out[2].timestamp_ns == host_ts);

    // > 50 ms stall resyncs relative to the new host timestamp.
    host_ts += 80'000'000;
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, host_ts, unused, state, out) ==
            3);
    CHECK(out[0].timestamp_ns == host_ts - 10'000'000);
    CHECK(out[1].timestamp_ns == host_ts - 5'000'000);
    CHECK(out[2].timestamp_ns == host_ts);

    // Zero or backward overlapping host timestamps stay strictly monotonic.
    const u64 before_overlap = state.timestamp_ns;
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, before_overlap, unused, state,
                           out) == 3);
    CHECK(out[0].timestamp_ns > before_overlap);
    CHECK(out[1].timestamp_ns > out[0].timestamp_ns);
    CHECK(out[2].timestamp_ns > out[1].timestamp_ns);

    const u64 after_zero = state.timestamp_ns;
    REQUIRE(ParseHidReport(ControllerProtocol::SwitchPro, report, before_overlap - 1000, unused,
                           state, out) == 3);
    CHECK(out[0].timestamp_ns > after_zero);
    CHECK(out[1].timestamp_ns > out[0].timestamp_ns);
    CHECK(out[2].timestamp_ns > out[1].timestamp_ns);
}

TEST_CASE("Physical controller instance matching and ambiguity rejection", "[input_common]") {
    CHECK(NormalizeDeviceIdentifier("E4:17:D8:DF:60:91") == "e417d8df6091");
    CHECK(NormalizeDeviceIdentifier(" ab-cd_ef 01 ") == "abcdef01");

    // Exact 48-bit Bluetooth MAC match and byte-reversed MAC match.
    CHECK(MatchesPhysicalInstance(0x0000e417d8df6091ULL, "", "e4:17:d8:df:60:91"));
    CHECK(MatchesPhysicalInstance(0x00009160dfd817e4ULL, "", "e4:17:d8:df:60:91"));
    CHECK_FALSE(MatchesPhysicalInstance(0x0000e417d8df6092ULL, "", "e4:17:d8:df:60:91"));
    CHECK_FALSE(MatchesPhysicalInstance(0x0000e417d8df6091ULL, "", ""));

    // Serial match ignores separators and casing.
    CHECK(MatchesPhysicalInstance(0, "AB-CD-1234", "ab:cd:12:34"));

    // Two same-model controllers with distinct MACs select the exact instance.
    const std::array<CandidateDevice, 2> two_macs{{
        {.path = "/dev/hidraw0",
         .physical_key = "dev0",
         .unique_id = "e4:17:d8:df:60:91",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = true},
        {.path = "/dev/hidraw1",
         .physical_key = "dev1",
         .unique_id = "aa:bb:cc:dd:ee:ff",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = true},
    }};
    InputCommon::SteamInputGyroReader::Target target{
        .vendor_id = NintendoVendorId,
        .product_id = 0x2009,
        .steam_handle = 0x0000aabbccddeeffULL,
    };
    CHECK(SelectPhysicalCandidate(target, two_macs) == std::optional<std::size_t>{1});

    // Inaccessible matched instance must NOT fall back to the other physical controller.
    std::array<CandidateDevice, 2> matched_inaccessible = two_macs;
    matched_inaccessible[1].accessible = false;
    CHECK_FALSE(SelectPhysicalCandidate(target, matched_inaccessible).has_value());

    // Two same-model controllers with no correlation must be rejected as ambiguous.
    const std::array<CandidateDevice, 2> ambiguous{{
        {.path = "/dev/hidraw0",
         .physical_key = "dev0",
         .unique_id = "",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = true},
        {.path = "/dev/hidraw1",
         .physical_key = "dev1",
         .unique_id = "",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = true},
    }};
    InputCommon::SteamInputGyroReader::Target uncorrelated{
        .vendor_id = NintendoVendorId,
        .product_id = 0x2009,
    };
    CHECK_FALSE(SelectPhysicalCandidate(uncorrelated, ambiguous).has_value());

    // Single physical device with no correlation is accepted.
    const std::array<CandidateDevice, 1> single{ambiguous[0]};
    CHECK(SelectPhysicalCandidate(uncorrelated, single) == std::optional<std::size_t>{0});

    // Multiple interfaces on the same physical device are not falsely ambiguous.
    const std::array<CandidateDevice, 2> multi_iface{{
        {.path = "iface0",
         .physical_key = "same_pad",
         .unique_id = "",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = true,
         .accessible = true},
        {.path = "iface1",
         .physical_key = "same_pad",
         .unique_id = "",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = true},
    }};
    CHECK(SelectPhysicalCandidate(uncorrelated, multi_iface) == std::optional<std::size_t>{1});

    // Inaccessible candidate with unrecoverable unique_id blocks ambiguous selection of B,
    // while still permitting exact identity-based selection for B.
    const std::array<CandidateDevice, 2> inaccessible_and_open{{
        {.path = "winhid_a",
         .physical_key = "dev_a",
         .unique_id = "",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = false},
        {.path = "winhid_b",
         .physical_key = "dev_b",
         .unique_id = "aa:bb:cc:dd:ee:ff",
         .protocol = ControllerProtocol::SwitchPro,
         .claimed = false,
         .accessible = true},
    }};
    InputCommon::SteamInputGyroReader::Target target_a{
        .vendor_id = NintendoVendorId,
        .product_id = 0x2009,
        .steam_handle = 0x0000112233445566ULL,
    };
    CHECK_FALSE(SelectPhysicalCandidate(target_a, inaccessible_and_open).has_value());
    CHECK(SelectPhysicalCandidate(target, inaccessible_and_open) == std::optional<std::size_t>{1});

    // Windows HID path VID/PID parsing across USB, BT Classic, and BLE path formats.
    u16 vid = 0;
    u16 pid = 0;
    REQUIRE(ParseWinHidPathIds(
        R"(\\?\hid#vid_057e&pid_2009&col01#7&1234abcd&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030})",
        vid, pid));
    CHECK(vid == 0x057E);
    CHECK(pid == 0x2009);
    REQUIRE(ParseWinHidPathIds(
        R"(\\?\hid#{00001124-0000-1000-8000-00805f9b34fb}_vid&0002057e_pid&2009#8&1234&0&0000#{guid})",
        vid, pid));
    CHECK(vid == 0x057E);
    CHECK(pid == 0x2009);
    REQUIRE(ParseWinHidPathIds(
        R"(\\?\hid#{00001812-0000-1000-8000-00805f9b34fb}_dev_vid&02054c_pid&0ce6_rev&0100#9&5678#)",
        vid, pid));
    CHECK(vid == 0x054C);
    CHECK(pid == 0x0CE6);
    CHECK_FALSE(ParseWinHidPathIds(R"(\\?\hid#generic_device#1)", vid, pid));
    CHECK_FALSE(ParseWinHidPathIds(R"(\\?\hid#vid_zzzz&pid_2009#1)", vid, pid));
}

TEST_CASE("Valve lizard-mode HID descriptor filter detects keyboard and mouse", "[input_common]") {
    constexpr std::array<u8, 6> mouse_desc{0x05, 0x01, 0x09, 0x02, 0xA1, 0x01};
    constexpr std::array<u8, 6> keyboard_desc{0x05, 0x01, 0x09, 0x06, 0xA1, 0x01};
    constexpr std::array<u8, 6> vendor_desc{0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1};
    constexpr std::array<u8, 6> gamepad_desc{0x05, 0x01, 0x09, 0x05, 0xA1, 0x01};
    constexpr std::array<u8, 3> short_desc{0x05, 0x01, 0x09};

    CHECK(IsGenericDesktopKeyboardOrMouseDescriptor(mouse_desc));
    CHECK(IsGenericDesktopKeyboardOrMouseDescriptor(keyboard_desc));
    CHECK_FALSE(IsGenericDesktopKeyboardOrMouseDescriptor(vendor_desc));
    CHECK_FALSE(IsGenericDesktopKeyboardOrMouseDescriptor(gamepad_desc));
    CHECK_FALSE(IsGenericDesktopKeyboardOrMouseDescriptor(short_desc));
    CHECK_FALSE(IsGenericDesktopKeyboardOrMouseDescriptor({}));
}
