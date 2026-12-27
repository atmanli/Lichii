// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <initializer_list>
#include <span>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "input_common/helpers/windows_usb_pnp.h"

namespace {

using InputCommon::WindowsUsbPnp::DeviceIdMatchesPrefix;
using InputCommon::WindowsUsbPnp::HasGCAdapterUsbDeviceWith;
using InputCommon::WindowsUsbPnp::HasXInput360UsbDeviceWith;
using InputCommon::WindowsUsbPnp::MultiSzContainsDeviceIdPrefix;
using InputCommon::WindowsUsbPnp::QueryDeviceIdListContainsPrefix;
using InputCommon::WindowsUsbPnp::QueryStatus;

std::vector<wchar_t> MakeMultiSz(std::initializer_list<std::wstring_view> entries) {
    std::vector<wchar_t> out;
    for (const std::wstring_view entry : entries) {
        out.insert(out.end(), entry.begin(), entry.end());
        out.push_back(L'\0');
    }
    out.push_back(L'\0');
    return out;
}

} // namespace

TEST_CASE("Windows USB PnP prefix matching enforces hardware ID boundaries", "[input_common]") {
    constexpr std::wstring_view xbox360 = L"USB\\VID_045E&PID_028E";
    constexpr std::wstring_view gc_adapter = L"USB\\VID_057E&PID_0337";

    CHECK(DeviceIdMatchesPrefix(L"USB\\VID_045E&PID_028E\\TEST0001", xbox360));
    CHECK(DeviceIdMatchesPrefix(L"usb\\vid_045e&pid_028e&ig_00\\7&1234&0&00", xbox360));
    CHECK(DeviceIdMatchesPrefix(L"USB\\VID_057E&PID_0337\\TEST0002", gc_adapter));
    CHECK(DeviceIdMatchesPrefix(L"usb\\vid_057e&pid_0337&mi_00\\6&1234&0&0000", gc_adapter));

    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\VID_045E&PID_028E", xbox360));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\VID_045E&PID_028E0\\TEST0001", xbox360));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\VID_045E&PID_028F\\TEST0001", xbox360));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\VID_057E&PID_03370\\TEST0002", gc_adapter));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\VID_057E&PID_2069\\TEST0003", gc_adapter));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\VID_045E&PID_028E\\TEST0001", L""));
}

TEST_CASE("Windows USB PnP enumerator matching accepts USB children only", "[input_common]") {
    constexpr std::wstring_view usb_prefix = L"USB\\";

    CHECK(DeviceIdMatchesPrefix(L"USB\\VID_2DC8&PID_3106\\TEST0001", usb_prefix));
    CHECK(DeviceIdMatchesPrefix(L"usb\\vid_045e&pid_0719\\TEST0002", usb_prefix));

    CHECK_FALSE(DeviceIdMatchesPrefix(L"USB\\", usb_prefix));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"USBSTOR\\DISK&VEN_TEST\\TEST0001", usb_prefix));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"HID\\VID_2DC8&PID_3106\\TEST0001", usb_prefix));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"BTHENUM\\DEV_001122334455\\TEST0001", usb_prefix));
    CHECK_FALSE(DeviceIdMatchesPrefix(L"ROOT\\VIGEMBUS\\0000", usb_prefix));
}

TEST_CASE("Windows USB PnP multi-string scan respects double-NUL and buffer bounds",
          "[input_common]") {
    SECTION("Empty and standard multi-string lists") {
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix({}, L"USB\\"));

        const std::array<wchar_t, 1> empty_list{L'\0'};
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix(empty_list, L"USB\\"));

        const auto multi_sz = MakeMultiSz(
            {L"USB\\VID_057E&PID_2069\\TEST0001", L"USB\\VID_057E&PID_0337\\TEST0002"});
        CHECK(MultiSzContainsDeviceIdPrefix(multi_sz, L"USB\\VID_057E&PID_0337"));
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix(multi_sz, L"USB\\VID_045E&PID_028E"));
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix(multi_sz, L""));
    }

    SECTION("Entries past the terminating double-NUL are ignored") {
        std::vector<wchar_t> trailing = MakeMultiSz({L"USB\\VID_057E&PID_2069\\TEST0001"});
        constexpr std::wstring_view hidden = L"USB\\VID_057E&PID_0337\\TEST0002";
        trailing.insert(trailing.end(), hidden.begin(), hidden.end());
        trailing.push_back(L'\0');
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix(trailing, L"USB\\VID_057E&PID_0337"));
    }

    SECTION("Unterminated spans stop at span bounds without reading trailing bytes") {
        constexpr std::wstring_view raw_id = L"USB\\VID_2DC8&PID_3106\\TEST0001";
        std::array<wchar_t, 64> raw_backing{};
        raw_backing.fill(L'X');
        for (std::size_t i = 0; i < raw_id.size(); ++i) {
            raw_backing[i] = raw_id[i];
        }
        const std::span<const wchar_t> unterminated{raw_backing.data(), raw_id.size()};
        CHECK(MultiSzContainsDeviceIdPrefix(unterminated, L"USB\\"));
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix(unterminated, L"USB\\VID_057E&PID_0337"));

        constexpr std::wstring_view exact_prefix = L"USB\\VID_045E&PID_028E";
        raw_backing.fill(L'\\');
        for (std::size_t i = 0; i < exact_prefix.size(); ++i) {
            raw_backing[i] = exact_prefix[i];
        }
        const std::span<const wchar_t> bare_span{raw_backing.data(), exact_prefix.size()};
        CHECK_FALSE(MultiSzContainsDeviceIdPrefix(bare_span, exact_prefix));
    }
}

TEST_CASE("Windows USB PnP policy checks class, fallback, retries, and errors", "[input_common]") {
    SECTION("XnaComposite USB hit short-circuits without running the fallback query") {
        int enum_calls = 0;
        CHECK(HasXInput360UsbDeviceWith(
            [](std::vector<wchar_t>& ids) {
                ids = MakeMultiSz({L"USB\\VID_2DC8&PID_3106\\TEST0001"});
                return QueryStatus::Success;
            },
            [&](std::vector<wchar_t>&) {
                ++enum_calls;
                return QueryStatus::Success;
            }));
        CHECK(enum_calls == 0);
    }

    SECTION("XnaComposite Play & Charge device triggers the class policy") {
        CHECK(HasXInput360UsbDeviceWith(
            [](std::vector<wchar_t>& ids) {
                ids = MakeMultiSz({L"USB\\VID_045E&PID_028F\\TEST0002"});
                return QueryStatus::Success;
            },
            [](std::vector<wchar_t>&) { return QueryStatus::Error; }));
    }

    SECTION("Non-USB XnaComposite entry falls through to the 045E:028E fallback") {
        CHECK(HasXInput360UsbDeviceWith(
            [](std::vector<wchar_t>& ids) {
                ids = MakeMultiSz({L"ROOT\\VIGEMBUS\\0000"});
                return QueryStatus::Success;
            },
            [](std::vector<wchar_t>& ids) {
                ids = MakeMultiSz({L"USB\\VID_045E&PID_028E\\TEST0003"});
                return QueryStatus::Success;
            }));
    }

    SECTION("Class query error checks fallback and leaves unrelated USB enabled") {
        CHECK_FALSE(HasXInput360UsbDeviceWith(
            [](std::vector<wchar_t>&) { return QueryStatus::Error; },
            [](std::vector<wchar_t>& ids) {
                ids = MakeMultiSz({L"USB\\VID_057E&PID_2069\\TEST0004"});
                return QueryStatus::Success;
            }));

        CHECK_FALSE(HasXInput360UsbDeviceWith(
            [](std::vector<wchar_t>&) { return QueryStatus::Error; },
            [](std::vector<wchar_t>&) { return QueryStatus::Error; }));
    }

    SECTION("BufferSmall retries once and stops after two attempts") {
        int attempts = 0;
        CHECK(QueryDeviceIdListContainsPrefix(
            [&](std::vector<wchar_t>& ids) {
                ++attempts;
                if (attempts == 1) {
                    return QueryStatus::BufferSmall;
                }
                ids = MakeMultiSz({L"USB\\VID_057E&PID_0337\\TEST0005"});
                return QueryStatus::Success;
            },
            L"USB\\VID_057E&PID_0337"));
        CHECK(attempts == 2);

        attempts = 0;
        CHECK_FALSE(QueryDeviceIdListContainsPrefix(
            [&](std::vector<wchar_t>&) {
                ++attempts;
                return QueryStatus::BufferSmall;
            },
            L"USB\\VID_057E&PID_0337"));
        CHECK(attempts == 2);
    }

    SECTION("Query errors fail without retrying") {
        int attempts = 0;
        CHECK_FALSE(QueryDeviceIdListContainsPrefix(
            [&](std::vector<wchar_t>&) {
                ++attempts;
                return QueryStatus::Error;
            },
            L"USB\\VID_057E&PID_0337"));
        CHECK(attempts == 1);
    }

    SECTION("GameCube adapter policy matches 057E:0337 only") {
        CHECK(HasGCAdapterUsbDeviceWith([](std::vector<wchar_t>& ids) {
            ids = MakeMultiSz({L"USB\\VID_057E&PID_0337\\TEST0006"});
            return QueryStatus::Success;
        }));
        CHECK_FALSE(HasGCAdapterUsbDeviceWith([](std::vector<wchar_t>& ids) {
            ids = MakeMultiSz({L"USB\\VID_057E&PID_2069\\TEST0007"});
            return QueryStatus::Success;
        }));
        CHECK_FALSE(HasGCAdapterUsbDeviceWith(
            [](std::vector<wchar_t>&) { return QueryStatus::Error; }));
    }
}
