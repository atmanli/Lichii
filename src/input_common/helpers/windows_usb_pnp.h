// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

namespace InputCommon::WindowsUsbPnp {

enum class QueryStatus {
    Success,
    BufferSmall,
    Error,
};

[[nodiscard]] constexpr bool DeviceIdMatchesPrefix(std::wstring_view instance_id,
                                                   std::wstring_view prefix) noexcept {
    if (prefix.empty() || instance_id.size() <= prefix.size()) {
        return false;
    }
    if (prefix.back() != L'\\') {
        const wchar_t boundary = instance_id[prefix.size()];
        if (boundary != L'\\' && boundary != L'&') {
            return false;
        }
    }
    constexpr auto to_upper_ascii = [](wchar_t ch) noexcept {
        return (ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - (L'a' - L'A')) : ch;
    };
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (to_upper_ascii(instance_id[i]) != to_upper_ascii(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool MultiSzContainsDeviceIdPrefix(std::span<const wchar_t> buffer,
                                                           std::wstring_view prefix) noexcept {
    if (prefix.empty()) {
        return false;
    }
    std::size_t pos = 0;
    while (pos < buffer.size() && buffer[pos] != L'\0') {
        std::size_t end = pos;
        while (end < buffer.size() && buffer[end] != L'\0') {
            ++end;
        }
        const std::wstring_view instance_id{buffer.data() + pos, end - pos};
        if (DeviceIdMatchesPrefix(instance_id, prefix)) {
            return true;
        }
        if (end >= buffer.size()) {
            break;
        }
        pos = end + 1;
    }
    return false;
}

template <typename QueryFn>
[[nodiscard]] bool QueryDeviceIdListContainsPrefix(QueryFn&& query, std::wstring_view prefix) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::vector<wchar_t> ids;
        const QueryStatus status = query(ids);
        if (status == QueryStatus::BufferSmall) {
            continue;
        }
        if (status != QueryStatus::Success) {
            return false;
        }
        return MultiSzContainsDeviceIdPrefix(ids, prefix);
    }
    return false;
}

template <typename ClassQueryFn, typename EnumQueryFn>
[[nodiscard]] bool HasXInput360UsbDeviceWith(ClassQueryFn&& query_xna_class,
                                             EnumQueryFn&& query_usb_enum) {
    if (QueryDeviceIdListContainsPrefix(query_xna_class, L"USB\\")) {
        return true;
    }
    return QueryDeviceIdListContainsPrefix(query_usb_enum, L"USB\\VID_045E&PID_028E");
}

template <typename EnumQueryFn>
[[nodiscard]] bool HasGCAdapterUsbDeviceWith(EnumQueryFn&& query_usb_enum) {
    return QueryDeviceIdListContainsPrefix(query_usb_enum, L"USB\\VID_057E&PID_0337");
}

#ifdef _WIN32
[[nodiscard]] bool HasXInput360UsbDevice();
[[nodiscard]] bool HasGCAdapterUsbDevice();
#endif

} // namespace InputCommon::WindowsUsbPnp
