// Only the signed, inbox Windows driver can be selected. Never accept a path,
// an INF, a hardware wildcard or an arbitrary device from the caller.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <netioapi.h>
#include "windows_adapter.h"
#include <newdev.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <devguid.h>

namespace {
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

DWORD Bind(HDEVINFO set, SP_DEVINFO_DATA& data, bool check) {
    if (DWORD blocked = CheckNetwork(set, data)) return blocked;
    SP_DEVINSTALL_PARAMS_W params{};
    params.cbSize = sizeof(params);
    if (!SetupDiGetDeviceInstallParamsW(set, &data, &params)) return GetLastError();
    params.Flags |= DI_ENUMSINGLEINF | DI_QUIETINSTALL;
    params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    DWORD len = GetSystemWindowsDirectoryW(params.DriverPath, MAX_PATH);
    if (!len || len + 16 >= MAX_PATH) return ERROR_BAD_PATHNAME;
    wcscat_s(params.DriverPath, L"\\INF\\winusb.inf");
    if (!SetupDiSetDeviceInstallParamsW(set, &data, &params) ||
        !SetupDiBuildDriverInfoList(set, &data, SPDIT_CLASSDRIVER)) return GetLastError();
    SP_DRVINFO_DATA_W driver{};
    driver.cbSize = sizeof(driver);
    for (DWORD i = 0; SetupDiEnumDriverInfoW(set, &data, SPDIT_CLASSDRIVER, i, &driver); ++i) {
        alignas(SP_DRVINFO_DETAIL_DATA_W) BYTE buffer[8192]{};
        auto* detail = reinterpret_cast<SP_DRVINFO_DETAIL_DATA_W*>(buffer);
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDriverInfoDetailW(set, &data, &driver, detail, sizeof(buffer), nullptr) ||
            _wcsicmp(detail->HardwareID, L"USB\\MS_COMP_WINUSB") || _wcsicmp(detail->SectionName, L"WINUSB")) continue;
        if (check) return ERROR_SUCCESS;
        if (DWORD blocked = CheckNetwork(set, data)) return blocked;
        BOOL reboot = FALSE;
        if (!DiInstallDevice(nullptr, set, &data, &driver, DIIDFLAG_NOFINISHINSTALLUI, &reboot)) return GetLastError();
        return reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
    }
    return ERROR_NOT_FOUND;
}
}

int wmain(int argc, wchar_t** argv) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (argc != 3 || !winadapter::Model(argv[2])) return ERROR_INVALID_PARAMETER;
    const bool restore = !wcscmp(argv[1], L"restore");
    const bool check = !wcscmp(argv[1], L"check");
    if (!restore && !check && wcscmp(argv[1], L"setup")) return ERROR_INVALID_PARAMETER;
    DWORD result = ERROR_DEVICE_NOT_CONNECTED;
    winadapter::Visit([&](const auto& d, HDEVINFO set, SP_DEVINFO_DATA& data) {
        if (_wcsicmp(d.id, argv[2])) return true;
        if (restore) {
            BOOL reboot = FALSE;
            // Only roll back the inbox association. Leave other WinUSB packages alone.
            HKEY key = SetupDiOpenDevRegKey(set, &data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
            if (key == INVALID_HANDLE_VALUE) { result = GetLastError(); return false; }
            wchar_t inf[MAX_PATH]{};
            DWORD size = sizeof(inf);
            auto status = RegGetValueW(key, nullptr, L"InfPath", RRF_RT_REG_SZ, nullptr, inf, &size);
            RegCloseKey(key);
            if (!d.winusb || status || _wcsicmp(inf, L"winusb.inf")) result = ERROR_INVALID_STATE;
            else if (!DiRollbackDriver(set, &data, nullptr, ROLLBACK_FLAG_NO_UI, &reboot)) result = GetLastError();
            else result = reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : ERROR_SUCCESS;
        } else if (d.winusb && !check) result = ERROR_SUCCESS;
        else result = Bind(set, data, check);
        return false;
    });
    return static_cast<int>(result);
}
