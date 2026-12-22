// Native discovery also sees adapters with no driver or a networking driver.
// Shared with the small elevated installer. No Qt or emulator code runs elevated.
#pragma once
#include "rtw8822bu_ids.h"
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <wchar.h>

namespace winadapter {
struct Device {
    wchar_t id[MAX_DEVICE_ID_LEN]{};
    const host::radio::VidPidEntry* model = nullptr;
    bool winusb = false;
};

inline const host::radio::VidPidEntry* Model(const wchar_t* id) {
    for (auto& model : host::radio::kRtw8822buDevices) {
        wchar_t prefix[40];
        swprintf_s(prefix, L"USB\\VID_%04X&PID_%04X\\", model.vid, model.pid);
        if (!_wcsnicmp(prefix, id, wcslen(prefix))) return &model;
    }
    return nullptr;
}

template<class F> bool Visit(F visit) {
    auto set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &data); ++i) {
        Device d;
        if (!SetupDiGetDeviceInstanceIdW(set, &data, d.id, MAX_DEVICE_ID_LEN, nullptr)) continue;
        d.model = Model(d.id);
        if (!d.model) continue;
        wchar_t service[256]{};
        d.winusb = SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_SERVICE, nullptr,
            reinterpret_cast<BYTE*>(service), sizeof(service), nullptr) && !_wcsicmp(service, L"WinUSB");
        if (!visit(d, set, data)) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    return true;
}
}
