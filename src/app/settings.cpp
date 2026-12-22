// Settings, kept by app::prefs (settings.ini).
#include "app/prefs.h"
#include "app/settings.h"
#include <algorithm>
#include <filesystem>

namespace app {

Settings Settings::Load() {
    using namespace prefs;
    Settings s;
    s.gamepad = GamepadMode(std::clamp(GetInt("GamepadMode", 0), 0, 3));
    // "Off" is not offered: a GamePad is always there, built in or real. (External, over UDP, is kept for an outside
    // GamePad emulator or radio bridge, chosen by editing the file.)
    if (s.gamepad == GamepadMode::None) s.gamepad = GamepadMode::BuiltIn;
    s.airAddress = Get("AirAddress").value_or("127.0.0.1");
    s.airPort = std::clamp(GetInt("AirPort", 50320), 1, 65535);
    s.usbWifiLocation = uint32_t(GetInt("UsbWifiLocation", 0));
    s.bluetooth = BluetoothMode(std::clamp(GetInt("BluetoothMode", 0), 0, 1));
    s.usbBtVidPid = uint32_t(GetInt("UsbBtDevice", 0));
    s.tvVolume = std::clamp(GetFloat("TvVolume", 1.0f), 0.0f, 1.0f);
    s.padVolume = std::clamp(GetInt("PadVolume", 0xc0), 0, 255);
    s.speakers = std::clamp(GetInt("Speakers", 0), 0, 3);
    s.tvSurround = GetBool("TvSurround", false);
    s.customNetwork = GetBool("CustomNetwork", false);
    s.usbKeyboard = GetBool("UsbKeyboard", false);
    s.padCamera = GetBool("PadCamera", true);
    s.padMicrophone = GetBool("PadMicrophone", true);
    s.sdCard = Get("SdCard").value_or("");
    s.usbDrive = Get("UsbDrive").value_or("");
    s.micDevice = Get("MicDevice").value_or("");
    s.cameraDevice = Get("CameraDevice").value_or("");
    s.padBattery = std::clamp(GetInt("PadBattery", 6), 1, 6);
    s.view = ViewMode(std::clamp(GetInt("ViewMode", 0), 0, 2));
    s.osdStats = GetBool("OsdStatistics", false);
    s.osdNotices = GetBool("OsdNotices", true);
    return s;
}

void Settings::Save() const {
    using namespace prefs;
    Set("GamepadMode", std::to_string(int(gamepad)));
    Set("AirAddress", airAddress);
    Set("AirPort", std::to_string(airPort));
    Set("UsbWifiLocation", std::to_string(usbWifiLocation));
    Set("BluetoothMode", std::to_string(int(bluetooth)));
    Set("UsbBtDevice", std::to_string(usbBtVidPid));
    Set("TvVolume", std::to_string(tvVolume));
    Set("PadVolume", std::to_string(padVolume));
    Set("Speakers", std::to_string(speakers));
    Set("TvSurround", tvSurround ? "1" : "0");
    Set("CustomNetwork", customNetwork ? "1" : "0");
    Set("UsbKeyboard", usbKeyboard ? "1" : "0");
    Set("PadCamera", padCamera ? "1" : "0");
    Set("PadMicrophone", padMicrophone ? "1" : "0");
    Set("PadBattery", std::to_string(padBattery));
    Set("ViewMode", std::to_string(int(view)));
    Set("OsdStatistics", osdStats ? "1" : "0");
    Set("OsdNotices", osdNotices ? "1" : "0");
    if (sdCard.empty()) Remove("SdCard"); else Set("SdCard", sdCard);
    if (usbDrive.empty()) Remove("UsbDrive"); else Set("UsbDrive", usbDrive);
    if (micDevice.empty()) Remove("MicDevice"); else Set("MicDevice", micDevice);
    if (cameraDevice.empty()) Remove("CameraDevice"); else Set("CameraDevice", cameraDevice);
}

std::string DefaultDataFolder() { return prefs::DataFolder(); }

std::vector<std::string> MissingSystemFiles(const std::string& folder, GamepadMode gamepad) {
    std::vector<std::string> need = { "system/console/fw_iosu.elf", "system/console/otp.bin", "system/console/seeprom.bin",
                                      "system/console/slc.bin", "system/console/slccmpt.bin", "system/console/mlc.bin",
                                      "system/console/espresso_ancast.key" };
    if (gamepad != GamepadMode::None) need.push_back("system/console/drh_fw.bin");
    if (gamepad == GamepadMode::BuiltIn) need.push_back("system/gamepad/flash.bin");
    std::vector<std::string> missing;
    std::error_code ec;
    for (const auto& f : need) if (!std::filesystem::exists(std::filesystem::path(folder) / f, ec)) missing.push_back(f);
    return missing;
}

} // namespace app
