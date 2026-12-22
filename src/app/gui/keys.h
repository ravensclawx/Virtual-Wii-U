// Keys as Qt reports them, turned into SDL scancodes (USB HID usages), the vocabulary of the key bindings in
// settings.ini and of the console's USB keyboard. The physical key is taken from the event's native scan code
// (Linux, X11 and Wayland: the XKB keycode, evdev + 8; Windows: the set-1 scan code with 0x100 for the extended
// ones, macOS uses the virtual key code from NSEvent), so a binding is a place on the keyboard whatever its layout; Qt's key code is the fallback.
#pragma once

class QKeyEvent;

namespace app::gui {

int ScancodeOf(const QKeyEvent& event);       // 0 when the key is not known
// The native scan code of a scancode on this system (for synthesised key events, the control pipe's uikey); 0 if none.
unsigned NativeScanCodeOf(int scancode);
// The Qt key code of a scancode, for synthesised events (0 if none).
int QtKeyOf(int scancode);

}
