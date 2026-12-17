#import <Foundation/Foundation.h>
#include "app/settings.h"
#include <filesystem>

namespace app {

Settings Settings::Load() {
    Settings s;
    @autoreleasepool {
        NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
        [d registerDefaults:@{ @"GamepadMode": @0, @"AirAddress": @"127.0.0.1", @"AirPort": @50320, @"UsbWifiLocation": @0, @"TvVolume": @1.0,
                               @"Speakers": @0, @"TvSurround": @NO, @"UsbKeyboard": @NO, @"ViewMode": @0,
                               @"PadBattery": @6, @"PadVolume": @0xc0 }];
        s.gamepad = GamepadMode(std::clamp<int>(int([d integerForKey:@"GamepadMode"]), 0, 3));
        // "Off" is no longer offered: a GamePad is always there, built in or real. (External, over UDP, is kept
        // for an outside GamePad emulator or radio bridge, chosen with `defaults write` only.)
        if (s.gamepad == GamepadMode::None) s.gamepad = GamepadMode::BuiltIn;
        s.airAddress = [d stringForKey:@"AirAddress"].UTF8String;
        s.airPort = std::clamp<int>(int([d integerForKey:@"AirPort"]), 1, 65535);
        s.usbWifiLocation = uint32_t([d integerForKey:@"UsbWifiLocation"]);
        s.tvVolume = std::clamp([d floatForKey:@"TvVolume"], 0.0f, 1.0f);
        s.padVolume = std::clamp<int>(int([d integerForKey:@"PadVolume"]), 0, 255);
        s.speakers = std::clamp<int>(int([d integerForKey:@"Speakers"]), 0, 2);
        s.tvSurround = [d boolForKey:@"TvSurround"];
        s.usbKeyboard = [d boolForKey:@"UsbKeyboard"];
        if (NSString* f = [d stringForKey:@"SdCard"]) s.sdCard = f.UTF8String;
        if (NSString* f = [d stringForKey:@"UsbDrive"]) s.usbDrive = f.UTF8String;
        s.padBattery = std::clamp<int>(int([d integerForKey:@"PadBattery"]), 1, 6);
        s.view = ViewMode(std::clamp<int>(int([d integerForKey:@"ViewMode"]), 0, 2));
    }
    return s;
}

void Settings::Save() const {
    @autoreleasepool {
        NSUserDefaults* d = NSUserDefaults.standardUserDefaults;
        [d removeObjectForKey:@"DataFolder"];
        [d setInteger:int(gamepad) forKey:@"GamepadMode"];
        [d setObject:@(airAddress.c_str()) forKey:@"AirAddress"];
        [d setInteger:airPort forKey:@"AirPort"];
        [d setInteger:NSInteger(usbWifiLocation) forKey:@"UsbWifiLocation"];
        [d setFloat:tvVolume forKey:@"TvVolume"];
        [d setInteger:padVolume forKey:@"PadVolume"];
        // The Mac's camera and microphone always stand in for the GamePad's: the old switches are gone.
        [d removeObjectForKey:@"UseCamera"];
        [d removeObjectForKey:@"UseMicrophone"];
        [d removeObjectForKey:@"Muted"];   // no mute any more: the volumes do it
        [d setInteger:speakers forKey:@"Speakers"];
        [d setBool:tvSurround forKey:@"TvSurround"];
        [d setBool:usbKeyboard forKey:@"UsbKeyboard"];
        [d setInteger:padBattery forKey:@"PadBattery"];
        [d removeObjectForKey:@"Appearance"];   // follows macOS global Light / Dark mode
        [d setInteger:int(view) forKey:@"ViewMode"];
        if (sdCard.empty()) [d removeObjectForKey:@"SdCard"]; else [d setObject:@(sdCard.c_str()) forKey:@"SdCard"];
        if (usbDrive.empty()) [d removeObjectForKey:@"UsbDrive"]; else [d setObject:@(usbDrive.c_str()) forKey:@"UsbDrive"];
    }
}

std::string DefaultDataFolder() {
    @autoreleasepool {
        NSString* base = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
        if (!base.length) return {};
        return [base stringByAppendingPathComponent:@"Virtual Wii U"].UTF8String;
    }
}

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

}
