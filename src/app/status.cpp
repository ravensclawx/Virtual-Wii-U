#include "app/status.h"
#include "console/smc.h"
#include "gamepad/gamepad.h"
#include <cstdio>
#include "remote/wii_remote.h"

namespace app {

namespace {

void Add(std::string& all, const std::string& part) {
    if (part.empty()) return;
    if (!all.empty()) all += " · ";
    all += part;
}

// A controller with a link: its four player lamps, and its motor while that runs.
std::string Controller(const char* name, remote::Kind kind) {
    const remote::Feedback& f = remote::TheFeedback(kind);
    if (!f.linked.load()) return {};
    std::string s = name;
    s += ' ';
    const unsigned leds = f.leds.load();
    for (unsigned i = 0; i < 4; i++) s += (leds >> i & 1u) ? "●" : "○";
    if (f.rumble.load()) s += " rumble";
    return s;
}

// The console's lamps. The colours are what console/smc.h takes the system software's commands to mean
// (assumptions, labelled there); the notification lamp's register is shown as written, its bits not being known.
std::string Console(uint32_t lamps) {
    using C = console::Lamps::Colour;
    const C power = C(lamps & 0xFFu); const bool pulsing = (lamps >> 8 & 1u) != 0; const unsigned notification = lamps >> 16 & 0xFFu;
    std::string s;
    switch (power) {
        case C::Unset: break;
        case C::Off: s = "POWER off"; break;
        case C::Blue: s = "POWER blue"; break;
        case C::Orange: s = "POWER orange"; break;
        case C::Red: s = "POWER red"; break;
    }
    if (pulsing && !s.empty()) s += ", pulsing";
    if (notification) { char b[40]; std::snprintf(b, sizeof b, "%snotification 0x%02X", s.empty() ? "" : ", ", notification); s += b; }
    return s;
}

}

std::string StatusText(uint32_t lamps) {
    std::string s;
    Add(s, Console(lamps));
    if (gamepad::Running() && gamepad::Rumbling()) Add(s, "GamePad rumble");
    Add(s, Controller("Wii Remote", remote::Kind::Remote));
    Add(s, Controller("Pro Controller", remote::Kind::Pro));
    return s;
}

}
