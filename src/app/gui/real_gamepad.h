// Switching between the built-in GamePad and a real one reached through a supported USB Wi-Fi adapter. Main thread.
#pragma once
#include <functional>
#include <vector>
#include "host/radio/radio_device.h"

class QWidget;

namespace app { struct Ui; }

namespace app::gui {

// The supported adapters plugged in now. Looked for every two seconds on a thread of its own (libusb; the Mac
// had IOKit's arrival notices); `changed` runs on the main thread after every change.
const std::vector<host::radio::RadioAdapterInfo>& RealGamePadAdapters();
void WatchRealGamePadAdapters(std::function<void()> changed);
void StopWatchingRealGamePadAdapters();

// The toolbar's and the GamePad menu's switch: after the person confirms, the console and the built-in GamePad
// turn off (saving), and the program starts again with the other GamePad.
void ToggleRealGamePad(Ui& ui, QWidget* parent);
void SwitchBluetoothMode(Ui& ui, QWidget* parent, bool passthrough, uint32_t vidPid);

#ifdef _WIN32
bool PrepareWindowsAdapter(QWidget* parent, uint32_t location, bool manage);
bool PrepareWindowsBluetoothAdapter(QWidget* parent, uint32_t vidPid, bool manage);
#endif

}
