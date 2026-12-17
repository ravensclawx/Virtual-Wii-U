// Switching between the built-in GamePad and a real one reached through a supported USB Wi-Fi adapter.
// Main thread only.
#pragma once
#import <Cocoa/Cocoa.h>
#include <vector>
#include "host/radio/radio_device.h"

namespace app { struct Ui; }

namespace app::gui {

// The supported adapters plugged in now. Kept current by IOKit's USB arrival and removal notices; `changed` runs
// on the main thread after every change (set once, before the first call).
const std::vector<host::radio::RadioAdapterInfo>& RealGamePadAdapters();
void WatchRealGamePadAdapters(void (^changed)(void));

// The toolbar's and the GamePad menu's switch: after the person confirms, the console and the built-in GamePad
// turn off (saving), and the program starts again with the other GamePad.
void ToggleRealGamePad(Ui& ui, NSWindow* parent);

}
