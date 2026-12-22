// Native discovery also sees adapters with no driver or a networking/Bluetooth driver.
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

struct BtDevice {
    wchar_t id[MAX_DEVICE_ID_LEN]{};
    wchar_t name[128]{};
    uint16_t vid = 0;
    uint16_t pid = 0;
    bool winusb = false;
    bool activeSystemBth = false;
};

inline const host::radio::VidPidEntry* Model(const wchar_t* id) {
    for (auto& model : host::radio::kRtw8822buDevices) {
        wchar_t prefix[40];
        swprintf_s(prefix, L"USB\\VID_%04X&PID_%04X\\", model.vid, model.pid);
        if (!_wcsnicmp(prefix, id, wcslen(prefix))) return &model;
    }
    return nullptr;
}

inline bool ParseVidPid(const wchar_t* id, uint16_t& vid, uint16_t& pid) {
    const wchar_t* v = wcsstr(id, L"VID_");
    const wchar_t* p = v ? wcsstr(v, L"&PID_") : nullptr;
    if (!v || !p) return false;
    wchar_t* endV = nullptr;
    wchar_t* endP = nullptr;
    unsigned long vv = wcstoul(v + 4, &endV, 16);
    unsigned long pp = wcstoul(p + 5, &endP, 16);
    if (endV != v + 8 || endP != p + 9) return false;
    vid = static_cast<uint16_t>(vv);
    pid = static_cast<uint16_t>(pp);
    return true;
}

inline const wchar_t* BtVendorName(uint16_t vid) {
    switch (vid) {
    case 0x0B05: return L"ASUS";
    case 0x0A12: return L"CSR";
    case 0x0BDA: return L"Realtek";
    case 0x0A5C: return L"Broadcom";
    case 0x8087: return L"Intel";
    case 0x2357: return L"TP-Link";
    case 0x057E: return L"Nintendo";
    case 0x13D3: return L"Realtek";
    case 0x0CF3: return L"Qualcomm Atheros";
    case 0x0E8D: return L"MediaTek";
    case 0x33FA: return L"Barrot";
    default:     return nullptr;
    }
}

inline bool IsBluetoothHci(HDEVINFO set, SP_DEVINFO_DATA& data) {
    wchar_t buf[2048]{};
    DWORD regType = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_COMPATIBLEIDS, &regType,
            reinterpret_cast<BYTE*>(buf), sizeof(buf) - sizeof(wchar_t), nullptr))
        return false;
    for (const wchar_t* s = buf; *s; s += wcslen(s) + 1) {
        if (!_wcsicmp(s, L"USB\\Class_E0&SubClass_01&Prot_01")) return true;
    }
    return false;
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

inline bool HasWinUsbChildMi00(HDEVINFO set, uint16_t vid, uint16_t pid) {
    wchar_t prefix[48];
    swprintf_s(prefix, L"USB\\VID_%04X&PID_%04X&MI_00\\", vid, pid);
    SP_DEVINFO_DATA child{};
    child.cbSize = sizeof(child);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &child); ++i) {
        wchar_t cid[MAX_DEVICE_ID_LEN]{};
        if (!SetupDiGetDeviceInstanceIdW(set, &child, cid, MAX_DEVICE_ID_LEN, nullptr)) continue;
        if (_wcsnicmp(cid, prefix, wcslen(prefix))) continue;
        wchar_t svc[256]{};
        if (SetupDiGetDeviceRegistryPropertyW(set, &child, SPDRP_SERVICE, nullptr,
                reinterpret_cast<BYTE*>(svc), sizeof(svc), nullptr) &&
            (!_wcsicmp(svc, L"WinUSB") || !_wcsicmp(svc, L"libusbK") || !_wcsicmp(svc, L"libusb0"))) {
            return true;
        }
    }
    return false;
}

template<class F> bool VisitBluetooth(F visit) {
    auto set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return false;
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &data); ++i) {
        BtDevice d;
        if (!SetupDiGetDeviceInstanceIdW(set, &data, d.id, MAX_DEVICE_ID_LEN, nullptr)) continue;
        // Skip composite child interfaces (&MI_xx); represent each physical dongle by its root device.
        if (wcsstr(d.id, L"&MI_")) continue;
        if (!ParseVidPid(d.id, d.vid, d.pid)) continue;
        if (!IsBluetoothHci(set, data)) continue;

        wchar_t service[256]{};
        const bool hasService = SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_SERVICE, nullptr,
            reinterpret_cast<BYTE*>(service), sizeof(service), nullptr) != FALSE;
        d.winusb = hasService && (!_wcsicmp(service, L"WinUSB") || !_wcsicmp(service, L"libusbK") || !_wcsicmp(service, L"libusb0"));
        if (!d.winusb && hasService && !_wcsicmp(service, L"usbccgp")) {
            d.winusb = HasWinUsbChildMi00(set, d.vid, d.pid);
        }

        ULONG devStatus = 0, problem = 0;
        const bool runningOk = (CM_Get_DevNode_Status(&devStatus, &problem, data.DevInst, 0) == CR_SUCCESS) &&
                               (devStatus & DN_STARTED) && !(devStatus & DN_HAS_PROBLEM);
        d.activeSystemBth = hasService && !_wcsicmp(service, L"BTHUSB") && runningOk;

        wchar_t desc[128]{};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_FRIENDLYNAME, nullptr,
                reinterpret_cast<BYTE*>(desc), sizeof(desc), nullptr)) {
            SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_DEVICEDESC, nullptr,
                reinterpret_cast<BYTE*>(desc), sizeof(desc), nullptr);
        }
        const wchar_t* vname = BtVendorName(d.vid);
        if (desc[0] && _wcsicmp(desc, L"Generic Bluetooth Adapter") && _wcsicmp(desc, L"WinUSB Device") &&
            _wcsicmp(desc, L"Bluetooth Controller")) {
            swprintf_s(d.name, L"%s (%04X:%04X)", desc, d.vid, d.pid);
        } else if (vname) {
            swprintf_s(d.name, L"%s USB Bluetooth Adapter (%04X:%04X)", vname, d.vid, d.pid);
        } else {
            swprintf_s(d.name, L"USB Bluetooth Adapter (%04X:%04X)", d.vid, d.pid);
        }

        if (!visit(d, set, data)) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    return true;
}
}
