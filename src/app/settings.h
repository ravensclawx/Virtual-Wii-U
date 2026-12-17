// What the person has chosen, kept in the Mac's preferences for this application.
#pragma once
#include <string>
#include <vector>
#include "console/console.h"
#include "app/window.h"

namespace app {

using console::GamepadMode;

struct Settings {
    GamepadMode gamepad = GamepadMode::BuiltIn;
    std::string airAddress = "127.0.0.1";         // GamepadMode::External
    int airPort = 50320;
    uint32_t usbWifiLocation = 0;                 // GamepadMode::UsbWifi (0 = automatic)
    float tvVolume = 1.0f;
    int padVolume = 0xc0;                         // the GamePad's volume slider, 0..255 (gamepad::SetVolume)
    int speakers = 0;                             // which loudspeaker is heard: 0 both, 1 the television's, 2 the GamePad's
    bool tvSurround = false;                      // the television takes six-channel sound (5.1); else two channels only
    bool usbKeyboard = false;                     // plug the Mac's keyboard into a Wii U USB port (HID boot keyboard)
    int padBattery = 6;                           // the GamePad's battery level, 1..6 (gamepad::Battery)
    ViewMode view = ViewMode::Both;
    std::string sdCard, usbDrive;                 // the image files in the SD card slot and the USB port; empty: nothing there

    static Settings Load();
    void Save() const;
};

// The macOS system data folder (~/Library/Application Support/Virtual Wii U).
std::string DefaultDataFolder();
// The system files a start needs that are not in `folder` (paths relative to it); empty when all are there.
std::vector<std::string> MissingSystemFiles(const std::string& folder, GamepadMode gamepad);

}
