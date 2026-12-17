#include "app/gui/real_gamepad.h"
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/IOUSBLib.h>
#include "app/frontend.h"
#include "app/ui.h"
#include "host/radio/usb_air_bridge.h"
#include <algorithm>

namespace app::gui {

namespace {

std::vector<host::radio::RadioAdapterInfo> g_adapters;
void (^g_changed)(void) = nil;
IONotificationPortRef g_port = nullptr;
bool g_rescanPending = false;

NSString* const kSkipConfirm = @"RealGamePadSkipConfirm";

void Rescan() {
    g_rescanPending = false;
    auto now = host::radio::UsbAirBridge::ListAdapters();
    const bool same = now.size() == g_adapters.size() &&
        std::equal(now.begin(), now.end(), g_adapters.begin(), [](const auto& a, const auto& b) {
            return a.locationId == b.locationId && a.vid == b.vid && a.pid == b.pid;
        });
    g_adapters = std::move(now);
    if (!same && g_changed) g_changed();
}

// A USB device came or went. Several notices arrive together for one plug (hubs, interfaces), and the device's
// registry entry settles a moment after its first notice: look once, a little later.
void UsbChanged(void*, io_iterator_t it) {
    while (io_object_t o = IOIteratorNext(it)) IOObjectRelease(o);
    if (g_rescanPending) return;
    g_rescanPending = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ Rescan(); });
}

void Arm(const io_name_t type) {
    io_iterator_t it = 0;
    if (IOServiceAddMatchingNotification(g_port, type, IOServiceMatching("IOUSBHostDevice"), UsbChanged, nullptr, &it)
            == KERN_SUCCESS)
        UsbChanged(nullptr, it);   // drains the devices already there and arms the notice
}

NSString* Str(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }

void Switch(Ui& ui) {
    Settings& s = ui.settings;
    if (s.gamepad == GamepadMode::UsbWifi) {
        s.gamepad = GamepadMode::BuiltIn;
    } else {
        s.gamepad = GamepadMode::UsbWifi;
        // The adapter chosen in Settings, if it is the one plugged in; otherwise the first one there.
        const bool present = std::any_of(g_adapters.begin(), g_adapters.end(),
            [&](const auto& a) { return a.locationId == s.usbWifiLocation; });
        if (!present) s.usbWifiLocation = 0;
    }
    s.Save();
    ui.restart = true;
    ui.frontend->turnOff.store(true);   // the console and GamePad turn off and save; the program then starts again
}

} // namespace

const std::vector<host::radio::RadioAdapterInfo>& RealGamePadAdapters() { return g_adapters; }

void WatchRealGamePadAdapters(void (^changed)(void)) {
    g_changed = changed;
    if (g_port) return;
    g_port = IONotificationPortCreate(kIOMainPortDefault);
    CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(g_port), kCFRunLoopCommonModes);
    Arm(kIOFirstMatchNotification);
    Arm(kIOTerminatedNotification);
    Rescan();
}

void ToggleRealGamePad(Ui& ui, NSWindow* parent) {
    if (ui.restart || ui.frontend->quit.load() || ui.frontend->turnOff.load()) return;
    const bool toReal = ui.settings.gamepad != GamepadMode::UsbWifi;
    if (toReal && g_adapters.empty()) return;
    if ([NSUserDefaults.standardUserDefaults boolForKey:kSkipConfirm]) { Switch(ui); return; }

    NSAlert* a = [NSAlert new];
    a.alertStyle = NSAlertStyleInformational;
    a.icon = [NSImage imageWithSystemSymbolName:@"antenna.radiowaves.left.and.right" accessibilityDescription:nil];
    if (toReal) {
        a.messageText = @"Connect Real GamePad?";
        a.informativeText = [NSString stringWithFormat:@"The console will restart and use “%@”. Unsaved progress will be lost.",
                                                       Str(g_adapters.front().displayName)];
    } else {
        a.messageText = @"Use Built-in GamePad?";
        a.informativeText = @"The console will restart. Unsaved progress will be lost.";
    }
    [a addButtonWithTitle:@"Restart"];
    [a addButtonWithTitle:@"Cancel"];
    a.showsSuppressionButton = YES;
    a.suppressionButton.title = @"Don’t ask again";
    Ui* u = &ui;
    auto done = ^(NSModalResponse r) {
        if (r != NSAlertFirstButtonReturn) return;
        if (a.suppressionButton.state == NSControlStateValueOn)
            [NSUserDefaults.standardUserDefaults setBool:YES forKey:kSkipConfirm];
        Switch(*u);
    };
    if (parent) [a beginSheetModalForWindow:parent completionHandler:done];
    else done([a runModal]);
}

} // namespace app::gui
