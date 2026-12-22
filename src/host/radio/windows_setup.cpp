// Only signed, inbox Windows drivers (winusb.inf / usb.inf) can be selected.
// Never accept a path, an INF, a hardware wildcard or an arbitrary device from the caller.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <netioapi.h>
#include "windows_adapter.h"
#include <newdev.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <devguid.h>

namespace {
constexpr GUID kGuidUsbDevice = {
    0x88BAE032, 0x5A81, 0x49F0, { 0xBC, 0x3D, 0xA4, 0xFF, 0x13, 0x82, 0x16, 0xD6 }
};
constexpr GUID kGuidUsb = {
    0x36FC9E60, 0xC465, 0x11CF, { 0x80, 0x56, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 }
};

DWORD CheckNetwork(HDEVINFO set, SP_DEVINFO_DATA& data) {
    if (!IsEqualGUID(data.ClassGuid, GUID_DEVCLASS_NET)) return ERROR_SUCCESS;
    HKEY key = SetupDiOpenDevRegKey(set, &data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
    if (key == INVALID_HANDLE_VALUE) return ERROR_BUSY;
    wchar_t id[64]{};
    DWORD size = sizeof(id);
    auto result = RegGetValueW(key, nullptr, L"NetCfgInstanceId", RRF_RT_REG_SZ, nullptr, id, &size);
    RegCloseKey(key);
    GUID guid{};
    MIB_IF_ROW2 row{};
    if (result || FAILED(CLSIDFromString(id, &guid)) ||
        ConvertInterfaceGuidToLuid(&guid, &row.InterfaceLuid) || GetIfEntry2(&row) ||
        row.MediaConnectState != MediaConnectStateDisconnected || row.OperStatus == IfOperStatusUp)
        return ERROR_BUSY;
    return ERROR_SUCCESS;
}

DWORD BindInboxInf(HDEVINFO set, SP_DEVINFO_DATA& data, bool check, bool checkNet,
                   const wchar_t* infName, const wchar_t* matchHwid, const wchar_t* matchSection,
                   const GUID& targetClassGuid, const wchar_t* targetClassName, const wchar_t* targetClassGuidStr) {
    if (checkNet) {
        if (DWORD blocked = CheckNetwork(set, data)) return blocked;
    }

    if (check) {
        SetupDiDestroyDriverInfoList(set, nullptr, SPDIT_CLASSDRIVER);
        SP_DEVINSTALL_PARAMS_W params{};
        params.cbSize = sizeof(params);
        if (!SetupDiGetDeviceInstallParamsW(set, nullptr, &params)) return GetLastError();
        params.Flags |= DI_ENUMSINGLEINF | DI_QUIETINSTALL;
        params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
        DWORD len = GetSystemWindowsDirectoryW(params.DriverPath, MAX_PATH);
        if (!len || len + 32 >= MAX_PATH) return ERROR_BAD_PATHNAME;
        wcscat_s(params.DriverPath, L"\\INF\\");
        wcscat_s(params.DriverPath, infName);
        if (!SetupDiSetDeviceInstallParamsW(set, nullptr, &params) ||
            !SetupDiBuildDriverInfoList(set, nullptr, SPDIT_CLASSDRIVER)) return GetLastError();
        SP_DRVINFO_DATA_W driver{};
        driver.cbSize = sizeof(driver);
        for (DWORD i = 0; SetupDiEnumDriverInfoW(set, nullptr, SPDIT_CLASSDRIVER, i, &driver); ++i) {
            alignas(SP_DRVINFO_DETAIL_DATA_W) BYTE buffer[8192]{};
            auto* detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buffer);
            detail->cbSize = sizeof(*detail);
            if (!SetupDiGetDriverInfoDetailW(set, nullptr, &driver, detail, sizeof(buffer), nullptr) ||
                _wcsicmp(detail->HardwareID, matchHwid) || _wcsicmp(detail->SectionName, matchSection)) continue;
            return ERROR_SUCCESS;
        }
        return ERROR_NOT_FOUND;
    }

    wchar_t devId[MAX_DEVICE_ID_LEN]{};
    if (!SetupDiGetDeviceInstanceIdW(set, &data, devId, MAX_DEVICE_ID_LEN, nullptr)) return GetLastError();

    wchar_t oldClass[128]{}, oldGuid[128]{};
    DWORD oldClassBytes = 0, oldGuidBytes = 0;
    const bool hadClass = SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_CLASS, nullptr,
        reinterpret_cast<BYTE*>(oldClass), sizeof(oldClass), &oldClassBytes) != FALSE;
    const bool hadGuid = SetupDiGetDeviceRegistryPropertyW(set, &data, SPDRP_CLASSGUID, nullptr,
        reinterpret_cast<BYTE*>(oldGuid), sizeof(oldGuid), &oldGuidBytes) != FALSE;
    const bool switchedClass = !IsEqualGUID(data.ClassGuid, targetClassGuid);

    auto restoreClass = [&] {
        if (!switchedClass) return;
        if (hadClass) SetupDiSetDeviceRegistryPropertyW(set, &data, SPDRP_CLASS, reinterpret_cast<const BYTE*>(oldClass), oldClassBytes);
        if (hadGuid) SetupDiSetDeviceRegistryPropertyW(set, &data, SPDRP_CLASSGUID, reinterpret_cast<const BYTE*>(oldGuid), oldGuidBytes);
    };

    if (switchedClass) {
        SetupDiSetDeviceRegistryPropertyW(set, &data, SPDRP_CLASS,
            reinterpret_cast<const BYTE*>(targetClassName), DWORD((wcslen(targetClassName) + 1) * sizeof(wchar_t)));
        SetupDiSetDeviceRegistryPropertyW(set, &data, SPDRP_CLASSGUID,
            reinterpret_cast<const BYTE*>(targetClassGuidStr), DWORD((wcslen(targetClassGuidStr) + 1) * sizeof(wchar_t)));
    }

    HDEVINFO workSet = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (workSet == INVALID_HANDLE_VALUE) { restoreClass(); return GetLastError(); }
    SP_DEVINFO_DATA workData{};
    workData.cbSize = sizeof(workData);
    if (!SetupDiOpenDeviceInfoW(workSet, devId, nullptr, 0, &workData)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(workSet);
        restoreClass();
        return err;
    }

    SP_DEVINSTALL_PARAMS_W params{};
    params.cbSize = sizeof(params);
    if (!SetupDiGetDeviceInstallParamsW(workSet, &workData, &params)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(workSet);
        restoreClass();
        return err;
    }
    params.Flags |= DI_ENUMSINGLEINF | DI_QUIETINSTALL;
    params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    DWORD len = GetSystemWindowsDirectoryW(params.DriverPath, MAX_PATH);
    if (!len || len + 32 >= MAX_PATH) {
        SetupDiDestroyDeviceInfoList(workSet);
        restoreClass();
        return ERROR_BAD_PATHNAME;
    }
    wcscat_s(params.DriverPath, L"\\INF\\");
    wcscat_s(params.DriverPath, infName);
    if (!SetupDiSetDeviceInstallParamsW(workSet, &workData, &params) ||
        !SetupDiBuildDriverInfoList(workSet, &workData, SPDIT_CLASSDRIVER)) {
        DWORD err = GetLastError();
        SetupDiDestroyDeviceInfoList(workSet);
        restoreClass();
        return err;
    }

    SP_DRVINFO_DATA_W driver{};
    driver.cbSize = sizeof(driver);
    DWORD result = ERROR_NOT_FOUND;
    for (DWORD i = 0; SetupDiEnumDriverInfoW(workSet, &workData, SPDIT_CLASSDRIVER, i, &driver); ++i) {
        alignas(SP_DRVINFO_DETAIL_DATA_W) BYTE buffer[8192]{};
        auto* detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buffer);
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDriverInfoDetailW(workSet, &workData, &driver, detail, sizeof(buffer), nullptr) ||
            _wcsicmp(detail->HardwareID, matchHwid) || _wcsicmp(detail->SectionName, matchSection)) continue;
        if (checkNet) {
            if (DWORD blocked = CheckNetwork(set, data)) { result = blocked; break; }
        }
        BOOL reboot = FALSE;
        if (!DiInstallDevice(nullptr, workSet, &workData, &driver, DIIDFLAG_NOFINISHINSTALLUI, &reboot))
            result = GetLastError();
        else
            result = reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
        break;
    }

    SetupDiDestroyDeviceInfoList(workSet);
    if (result != ERROR_SUCCESS && result != ERROR_SUCCESS_REBOOT_REQUIRED) restoreClass();
    return result;
}

DWORD BindWinUsb(HDEVINFO set, SP_DEVINFO_DATA& data, bool check, bool checkNet) {
    return BindInboxInf(set, data, check, checkNet,
        L"winusb.inf", L"USB\\MS_COMP_WINUSB", L"WINUSB",
        kGuidUsbDevice, L"USBDevice", L"{88BAE032-5A81-49f0-BC3D-A4FF138216D6}");
}

DWORD BindComposite(HDEVINFO set, SP_DEVINFO_DATA& data, bool check) {
    return BindInboxInf(set, data, check, false,
        L"usb.inf", L"USB\\COMPOSITE", L"Composite.Dev",
        kGuidUsb, L"USB", L"{36FC9E60-C465-11CF-8056-444553540000}");
}

// Multi-interface USB Bluetooth dongles (Interface 0 = HCI, Interface 1 = ISO SCO voice) reject
// inbox winusb.sys on the root device (0xC0000182). Bind inbox usbccgp.sys (usb.inf) to split the
// dongle into MI_00 / MI_01, then bind inbox winusb.inf to MI_00 (the single-interface HCI node).
DWORD BindBluetoothCompositeWinUsb(HDEVINFO set, SP_DEVINFO_DATA& data, uint16_t vid, uint16_t pid, bool check) {
    if (check) {
        DWORD r1 = BindComposite(set, data, true);
        return r1 ? r1 : BindWinUsb(set, data, true, false);
    }
    DWORD r = BindComposite(set, data, false);
    if (r != ERROR_SUCCESS && r != ERROR_SUCCESS_REBOOT_REQUIRED) return r;

    wchar_t prefix[48];
    swprintf_s(prefix, L"USB\\VID_%04X&PID_%04X&MI_00\\", vid, pid);
    for (int attempt = 0; attempt < 25; ++attempt) {
        auto childSet = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (childSet != INVALID_HANDLE_VALUE) {
            SP_DEVINFO_DATA childData{};
            childData.cbSize = sizeof(childData);
            for (DWORD i = 0; SetupDiEnumDeviceInfo(childSet, i, &childData); ++i) {
                wchar_t cid[MAX_DEVICE_ID_LEN]{};
                if (!SetupDiGetDeviceInstanceIdW(childSet, &childData, cid, MAX_DEVICE_ID_LEN, nullptr)) continue;
                if (_wcsnicmp(cid, prefix, wcslen(prefix))) continue;
                DWORD wr = BindWinUsb(childSet, childData, false, false);
                SetupDiDestroyDeviceInfoList(childSet);
                return wr;
            }
            SetupDiDestroyDeviceInfoList(childSet);
        }
        Sleep(200);
    }
    // Single-interface dongle fallback: bind WinUSB directly to the root device.
    return BindWinUsb(set, data, false, false);
}

DWORD RollbackInbox(HDEVINFO set, SP_DEVINFO_DATA& data, bool allowUsbInf) {
    BOOL reboot = FALSE;
    HKEY key = SetupDiOpenDevRegKey(set, &data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
    if (key == INVALID_HANDLE_VALUE) return GetLastError();
    wchar_t inf[MAX_PATH]{};
    DWORD size = sizeof(inf);
    auto status = RegGetValueW(key, nullptr, L"InfPath", RRF_RT_REG_SZ, nullptr, inf, &size);
    RegCloseKey(key);
    const bool isWinUsb = !status && !_wcsicmp(inf, L"winusb.inf");
    const bool isUsb = allowUsbInf && !status && !_wcsicmp(inf, L"usb.inf");
    if (!isWinUsb && !isUsb) return ERROR_INVALID_STATE;
    if (!DiRollbackDriver(set, &data, nullptr, ROLLBACK_FLAG_NO_UI, &reboot)) return GetLastError();
    return reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
}
}

int wmain(int argc, wchar_t** argv) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (argc != 3) return ERROR_INVALID_PARAMETER;

    const bool isBt = !wcscmp(argv[1], L"bt-setup") || !wcscmp(argv[1], L"bt-restore") || !wcscmp(argv[1], L"bt-check");
    if (isBt) {
        const bool restore = !wcscmp(argv[1], L"bt-restore");
        const bool check = !wcscmp(argv[1], L"bt-check");
        DWORD result = ERROR_DEVICE_NOT_CONNECTED;
        winadapter::VisitBluetooth([&](const auto& d, HDEVINFO set, SP_DEVINFO_DATA& data) {
            if (_wcsicmp(d.id, argv[2])) return true;
            if (restore) result = RollbackInbox(set, data, true);
            else if (d.winusb && !check) result = ERROR_SUCCESS;
            else result = BindBluetoothCompositeWinUsb(set, data, d.vid, d.pid, check);
            return false;
        });
        return static_cast<int>(result);
    }

    if (!winadapter::Model(argv[2])) return ERROR_INVALID_PARAMETER;
    const bool restore = !wcscmp(argv[1], L"restore");
    const bool check = !wcscmp(argv[1], L"check");
    if (!restore && !check && wcscmp(argv[1], L"setup")) return ERROR_INVALID_PARAMETER;
    DWORD result = ERROR_DEVICE_NOT_CONNECTED;
    winadapter::Visit([&](const auto& d, HDEVINFO set, SP_DEVINFO_DATA& data) {
        if (_wcsicmp(d.id, argv[2])) return true;
        if (restore) result = d.winusb ? RollbackInbox(set, data, false) : ERROR_INVALID_STATE;
        else if (d.winusb && !check) result = ERROR_SUCCESS;
        else result = BindWinUsb(set, data, check, true);
        return false;
    });
    return static_cast<int>(result);
}
