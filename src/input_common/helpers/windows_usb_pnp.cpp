// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <windows.h>

#include <cfgmgr32.h>

#include "input_common/helpers/windows_usb_pnp.h"

namespace InputCommon::WindowsUsbPnp {

namespace {

QueryStatus QueryDeviceIdList(const wchar_t* filter, ULONG flags, std::vector<wchar_t>& ids) {
    ULONG size{};
    if (CM_Get_Device_ID_List_SizeW(&size, filter, flags) != CR_SUCCESS || size == 0) {
        return QueryStatus::Error;
    }

    ids.resize(size);
    const auto result = CM_Get_Device_ID_ListW(filter, ids.data(), size, flags);
    if (result == CR_BUFFER_SMALL) {
        return QueryStatus::BufferSmall;
    }
    return result == CR_SUCCESS ? QueryStatus::Success : QueryStatus::Error;
}

} // namespace

bool HasXInput360UsbDevice() {
    constexpr wchar_t xna_class_guid[] = L"{D61CA365-5AF4-4486-998B-9DB4734C6CA3}";
    constexpr ULONG class_flags = CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT;
    constexpr wchar_t usb_enumerator[] = L"USB";
    constexpr ULONG enum_flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;

    return HasXInput360UsbDeviceWith(
        [&](std::vector<wchar_t>& ids) {
            return QueryDeviceIdList(xna_class_guid, class_flags, ids);
        },
        [&](std::vector<wchar_t>& ids) {
            return QueryDeviceIdList(usb_enumerator, enum_flags, ids);
        });
}

bool HasGCAdapterUsbDevice() {
    constexpr wchar_t usb_enumerator[] = L"USB";
    constexpr ULONG enum_flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;

    return HasGCAdapterUsbDeviceWith([&](std::vector<wchar_t>& ids) {
        return QueryDeviceIdList(usb_enumerator, enum_flags, ids);
    });
}

} // namespace InputCommon::WindowsUsbPnp
