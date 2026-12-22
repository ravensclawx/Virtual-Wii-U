// The controls, their names, default keys and host controller bindings, and where the bindings are kept
// (app::prefs). A controller is six keys under its prefix ("Input.<type>." for the one in use,
// "Profile.<type>.<name>." for a saved profile): classic, nunchuk, pointer, slots (the scancodes, comma-separated, in
// ControlLabel order), pad (the host controller bindings in the same order: "" none, "b<n>" a button, "a+<n>" /
// "a-<n>" an axis pushed that way; SDL3's gamepad button and axis numbers) and device (the host controller's SDL
// GUID, empty for any). Files from before pad and device load with the default host controller bindings.
// The host controllers themselves (ListHostPads, CaptureHostPad, PadBindName) are in controls.cpp.
#include "app/input.h"
#include "app/prefs.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_gamepad.h>
#include <algorithm>
#include <set>
#include <sstream>
#include <string>

namespace app {

namespace {

const char* const kPadLabels[pad_ctrl::Count] = {
    "A", "B", "X", "Y",
    "L", "R", "ZL", "ZR",
    "+", "−", "Home",
    "Up", "Down", "Left", "Right",
    "Up", "Down", "Left", "Right", "Click",
    "Up", "Down", "Left", "Right", "Click",
    "Power", "TV", "Sync", "Volume −", "Volume +"
};

const char* const kProLabels[pro_ctrl::Count] = {
    "A", "B", "X", "Y",
    "L", "R", "ZL", "ZR",
    "+", "−", "Home",
    "Up", "Down", "Left", "Right",
    "Up", "Down", "Left", "Right", "Click",
    "Up", "Down", "Left", "Right", "Click"
};

const char* const kRemoteLabels[remote_ctrl::Count] = {
    "A", "B", "1", "2",
    "+", "−", "Home",
    "Up", "Down", "Left", "Right",
    "C", "Z",
    "Up", "Down", "Left", "Right",
    "Shake"
};

} // namespace

int ControlCount(EmulatedController c) {
    switch (c) {
        case EmulatedController::GamePad: return pad_ctrl::Count;
        case EmulatedController::ProController: return pro_ctrl::Count;
        case EmulatedController::WiiRemote: return remote_ctrl::Count;
    }
    return 0;
}

const char* ControlLabel(EmulatedController c, int index) {
    if (index < 0 || index >= ControlCount(c)) return "";
    switch (c) {
        case EmulatedController::GamePad: return kPadLabels[index];
        case EmulatedController::ProController: return kProLabels[index];
        case EmulatedController::WiiRemote: return kRemoteLabels[index];
    }
    return "";
}

namespace {
constexpr PadBind Btn(SDL_GamepadButton b) { return { PadBind::Button, uint8_t(b) }; }
constexpr PadBind AxPlus(SDL_GamepadAxis a) { return { PadBind::AxisPlus, uint8_t(a) }; }
constexpr PadBind AxMinus(SDL_GamepadAxis a) { return { PadBind::AxisMinus, uint8_t(a) }; }
} // namespace

ControllerConfig ControllerConfig::Defaults(EmulatedController type) {
    ControllerConfig c;
    c.type = type;
    // Host controllers: by the buttons' places, as on a Nintendo controller (SDL names them by place: the right
    // face button is A on a Wii U controller, B on an Xbox one, circle on a PlayStation one).
    if (type == EmulatedController::WiiRemote) {
        // The Wii Remote held sideways (D-pad on the left, 1 and 2 on the right, as New Super Mario Bros. U and
        // most remote-only titles use it), with a Nunchuk's controls on the left half of the host controller:
        // the D-pad turned a quarter (its Up is the remote's Right), right face button 2, bottom 1, top A, left B;
        // R shakes it; the left stick is the Nunchuk's, L its C and ZL its Z.
        auto& p = c.pad;
        p[remote_ctrl::Two] = Btn(SDL_GAMEPAD_BUTTON_EAST);
        p[remote_ctrl::One] = Btn(SDL_GAMEPAD_BUTTON_SOUTH);
        p[remote_ctrl::A] = Btn(SDL_GAMEPAD_BUTTON_NORTH);
        p[remote_ctrl::B] = Btn(SDL_GAMEPAD_BUTTON_WEST);
        p[remote_ctrl::Plus] = Btn(SDL_GAMEPAD_BUTTON_START);
        p[remote_ctrl::Minus] = Btn(SDL_GAMEPAD_BUTTON_BACK);
        p[remote_ctrl::Home] = Btn(SDL_GAMEPAD_BUTTON_GUIDE);
        p[remote_ctrl::DpadRight] = Btn(SDL_GAMEPAD_BUTTON_DPAD_UP);
        p[remote_ctrl::DpadLeft] = Btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        p[remote_ctrl::DpadUp] = Btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
        p[remote_ctrl::DpadDown] = Btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        p[remote_ctrl::Shake] = Btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        p[remote_ctrl::NunchukC] = Btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        p[remote_ctrl::NunchukZ] = AxPlus(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        p[remote_ctrl::NunchukUp] = AxMinus(SDL_GAMEPAD_AXIS_LEFTY);     // SDL's Y axes are positive downwards
        p[remote_ctrl::NunchukDown] = AxPlus(SDL_GAMEPAD_AXIS_LEFTY);
        p[remote_ctrl::NunchukLeft] = AxMinus(SDL_GAMEPAD_AXIS_LEFTX);
        p[remote_ctrl::NunchukRight] = AxPlus(SDL_GAMEPAD_AXIS_LEFTX);
    } else {
        auto& p = c.pad;
        p[pad_ctrl::A] = Btn(SDL_GAMEPAD_BUTTON_EAST);
        p[pad_ctrl::B] = Btn(SDL_GAMEPAD_BUTTON_SOUTH);
        p[pad_ctrl::X] = Btn(SDL_GAMEPAD_BUTTON_NORTH);
        p[pad_ctrl::Y] = Btn(SDL_GAMEPAD_BUTTON_WEST);
        p[pad_ctrl::L] = Btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        p[pad_ctrl::R] = Btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        p[pad_ctrl::ZL] = AxPlus(SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
        p[pad_ctrl::ZR] = AxPlus(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        p[pad_ctrl::Plus] = Btn(SDL_GAMEPAD_BUTTON_START);
        p[pad_ctrl::Minus] = Btn(SDL_GAMEPAD_BUTTON_BACK);
        p[pad_ctrl::Home] = Btn(SDL_GAMEPAD_BUTTON_GUIDE);
        p[pad_ctrl::DpadUp] = Btn(SDL_GAMEPAD_BUTTON_DPAD_UP);
        p[pad_ctrl::DpadDown] = Btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        p[pad_ctrl::DpadLeft] = Btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
        p[pad_ctrl::DpadRight] = Btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        p[pad_ctrl::LStickUp] = AxMinus(SDL_GAMEPAD_AXIS_LEFTY);
        p[pad_ctrl::LStickDown] = AxPlus(SDL_GAMEPAD_AXIS_LEFTY);
        p[pad_ctrl::LStickLeft] = AxMinus(SDL_GAMEPAD_AXIS_LEFTX);
        p[pad_ctrl::LStickRight] = AxPlus(SDL_GAMEPAD_AXIS_LEFTX);
        p[pad_ctrl::LStickClick] = Btn(SDL_GAMEPAD_BUTTON_LEFT_STICK);
        p[pad_ctrl::RStickUp] = AxMinus(SDL_GAMEPAD_AXIS_RIGHTY);
        p[pad_ctrl::RStickDown] = AxPlus(SDL_GAMEPAD_AXIS_RIGHTY);
        p[pad_ctrl::RStickLeft] = AxMinus(SDL_GAMEPAD_AXIS_RIGHTX);
        p[pad_ctrl::RStickRight] = AxPlus(SDL_GAMEPAD_AXIS_RIGHTX);
        p[pad_ctrl::RStickClick] = Btn(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
        // The GamePad's POWER, TV, SYNC and volume have no host controller button by default.
    }
    if (type == EmulatedController::WiiRemote) {
        c.keys[remote_ctrl::A] = SDL_SCANCODE_Z;
        c.keys[remote_ctrl::B] = SDL_SCANCODE_X;
        c.keys[remote_ctrl::One] = SDL_SCANCODE_1;
        c.keys[remote_ctrl::Two] = SDL_SCANCODE_2;
        c.keys[remote_ctrl::Plus] = SDL_SCANCODE_EQUALS;
        c.keys[remote_ctrl::Minus] = SDL_SCANCODE_MINUS;
        c.keys[remote_ctrl::Home] = SDL_SCANCODE_H;
        c.keys[remote_ctrl::DpadUp] = SDL_SCANCODE_UP;
        c.keys[remote_ctrl::DpadDown] = SDL_SCANCODE_DOWN;
        c.keys[remote_ctrl::DpadLeft] = SDL_SCANCODE_LEFT;
        c.keys[remote_ctrl::DpadRight] = SDL_SCANCODE_RIGHT;
        c.keys[remote_ctrl::NunchukC] = SDL_SCANCODE_C;
        c.keys[remote_ctrl::NunchukZ] = SDL_SCANCODE_V;
        c.keys[remote_ctrl::NunchukUp] = SDL_SCANCODE_W;
        c.keys[remote_ctrl::NunchukDown] = SDL_SCANCODE_S;
        c.keys[remote_ctrl::NunchukLeft] = SDL_SCANCODE_A;
        c.keys[remote_ctrl::NunchukRight] = SDL_SCANCODE_D;
        c.keys[remote_ctrl::Shake] = SDL_SCANCODE_R;
    } else {
        // The Pro Controller has the same button order through the stick clicks.
        static_assert(int(pro_ctrl::Count) == int(pad_ctrl::Power));
        c.keys[pad_ctrl::A] = SDL_SCANCODE_L;
        c.keys[pad_ctrl::B] = SDL_SCANCODE_K;
        c.keys[pad_ctrl::X] = SDL_SCANCODE_I;
        c.keys[pad_ctrl::Y] = SDL_SCANCODE_J;
        c.keys[pad_ctrl::L] = SDL_SCANCODE_Q;
        c.keys[pad_ctrl::R] = SDL_SCANCODE_E;
        c.keys[pad_ctrl::ZL] = SDL_SCANCODE_Z;
        c.keys[pad_ctrl::ZR] = SDL_SCANCODE_X;
        c.keys[pad_ctrl::Plus] = SDL_SCANCODE_RETURN;
        c.keys[pad_ctrl::Minus] = SDL_SCANCODE_BACKSPACE;
        c.keys[pad_ctrl::Home] = SDL_SCANCODE_H;
        c.keys[pad_ctrl::DpadUp] = SDL_SCANCODE_UP;
        c.keys[pad_ctrl::DpadDown] = SDL_SCANCODE_DOWN;
        c.keys[pad_ctrl::DpadLeft] = SDL_SCANCODE_LEFT;
        c.keys[pad_ctrl::DpadRight] = SDL_SCANCODE_RIGHT;
        c.keys[pad_ctrl::LStickUp] = SDL_SCANCODE_W;
        c.keys[pad_ctrl::LStickDown] = SDL_SCANCODE_S;
        c.keys[pad_ctrl::LStickLeft] = SDL_SCANCODE_A;
        c.keys[pad_ctrl::LStickRight] = SDL_SCANCODE_D;
        c.keys[pad_ctrl::LStickClick] = SDL_SCANCODE_F;
        c.keys[pad_ctrl::RStickUp] = SDL_SCANCODE_U;
        c.keys[pad_ctrl::RStickDown] = SDL_SCANCODE_N;
        c.keys[pad_ctrl::RStickLeft] = SDL_SCANCODE_B;
        c.keys[pad_ctrl::RStickRight] = SDL_SCANCODE_M;
        c.keys[pad_ctrl::RStickClick] = SDL_SCANCODE_G;
        if (type == EmulatedController::GamePad) {
            c.keys[pad_ctrl::Power] = SDL_SCANCODE_P;
            c.keys[pad_ctrl::Tv] = SDL_SCANCODE_T;
            c.keys[pad_ctrl::Sync] = SDL_SCANCODE_Y;
            c.keys[pad_ctrl::VolDown] = SDL_SCANCODE_LEFTBRACKET;
            c.keys[pad_ctrl::VolUp] = SDL_SCANCODE_RIGHTBRACKET;
        }
    }
    return c;
}

std::string KeyName(int code) {
    if (!code) return "—";
    switch (code) {
        case SDL_SCANCODE_RETURN: return "↩";
        case SDL_SCANCODE_BACKSPACE: return "⌫";
        case SDL_SCANCODE_UP: return "↑";
        case SDL_SCANCODE_DOWN: return "↓";
        case SDL_SCANCODE_LEFT: return "←";
        case SDL_SCANCODE_RIGHT: return "→";
    }
    const char* name = SDL_GetScancodeName(SDL_Scancode(code));
    if (name && name[0]) return name;
    return "Key " + std::to_string(code);
}

namespace {

const char* TypeKey(EmulatedController c) {
    switch (c) {
        case EmulatedController::GamePad: return "GamePad";
        case EmulatedController::ProController: return "ProController";
        case EmulatedController::WiiRemote: return "WiiRemote";
    }
    return "GamePad";
}

std::string PadText(const PadBind& b) {
    switch (b.kind) {
        case PadBind::Button: return "b" + std::to_string(b.index);
        case PadBind::AxisPlus: return "a+" + std::to_string(b.index);
        case PadBind::AxisMinus: return "a-" + std::to_string(b.index);
    }
    return {};
}

PadBind PadFromText(const std::string& t) {
    PadBind b;
    int n = -1;
    if (t.size() >= 2 && t[0] == 'b') {
        n = std::atoi(t.c_str() + 1);
        if (n >= 0 && n < SDL_GAMEPAD_BUTTON_COUNT) b = { PadBind::Button, uint8_t(n) };
    } else if (t.size() >= 3 && t[0] == 'a' && (t[1] == '+' || t[1] == '-')) {
        n = std::atoi(t.c_str() + 2);
        if (n >= 0 && n < SDL_GAMEPAD_AXIS_COUNT) b = { uint8_t(t[1] == '+' ? PadBind::AxisPlus : PadBind::AxisMinus), uint8_t(n) };
    }
    return b;
}

void Store(const std::string& prefix, const ControllerConfig& cfg) {
    std::string slots, pad;
    for (int i = 0; i < ControlCount(cfg.type); i++) {
        if (i) { slots += ','; pad += ','; }
        slots += std::to_string(cfg.keys[size_t(i)]);
        pad += PadText(cfg.pad[size_t(i)]);
    }
    prefs::Set(prefix + "classic", std::to_string(cfg.classic));
    prefs::Set(prefix + "nunchuk", cfg.nunchuk ? "1" : "0");
    prefs::Set(prefix + "pointer", cfg.mousePointer ? "1" : "0");
    prefs::Set(prefix + "pad", pad);
    prefs::Set(prefix + "device", cfg.device);
    prefs::Set(prefix + "slots", slots);
}

ControllerConfig Fetch(const std::string& prefix, EmulatedController type) {
    ControllerConfig cfg = ControllerConfig::Defaults(type);
    cfg.classic = std::clamp(prefs::GetInt(prefix + "classic", 0), 0, 2);
    cfg.nunchuk = prefs::GetBool(prefix + "nunchuk", cfg.nunchuk);
    cfg.mousePointer = prefs::GetBool(prefix + "pointer", cfg.mousePointer);
    if (const auto slots = prefs::Get(prefix + "slots")) {
        std::stringstream ss(*slots);
        std::string item;
        for (int i = 0; i < ControlCount(type) && std::getline(ss, item, ','); i++) {
            const int code = std::atoi(item.c_str());
            cfg.keys[size_t(i)] = code >= 0 && code < SDL_SCANCODE_COUNT ? code : 0;
        }
    }
    if (const auto pad = prefs::Get(prefix + "pad")) {
        // Every control in the list, so an empty item is "none" and a missing one (fewer controls when it was
        // saved) keeps its default.
        size_t at = 0;
        for (int i = 0; i < ControlCount(type) && at <= pad->size(); i++) {
            size_t comma = pad->find(',', at);
            if (comma == std::string::npos) comma = pad->size();
            cfg.pad[size_t(i)] = PadFromText(pad->substr(at, comma - at));
            at = comma + 1;
        }
    }
    cfg.device = prefs::Get(prefix + "device").value_or("");
    return cfg;
}

std::string ProfilePrefix(EmulatedController type, const std::string& name) {
    return std::string("Profile.") + TypeKey(type) + "." + name + ".";
}

} // namespace

InputConfig InputConfig::Load() {
    InputConfig cfg;
    const int active = prefs::GetInt("Input.active", 0);
    if (active >= 0 && active <= 2) cfg.active = EmulatedController(active);
    cfg.gamepad = Fetch("Input.GamePad.", EmulatedController::GamePad);
    cfg.pro = Fetch("Input.ProController.", EmulatedController::ProController);
    cfg.remote = Fetch("Input.WiiRemote.", EmulatedController::WiiRemote);
    return cfg;
}

void InputConfig::Save() const {
    prefs::Set("Input.active", std::to_string(int(active)));
    Store("Input.GamePad.", gamepad);
    Store("Input.ProController.", pro);
    Store("Input.WiiRemote.", remote);
}

std::vector<std::string> ListInputProfiles(EmulatedController type) {
    const std::string prefix = std::string("Profile.") + TypeKey(type) + ".";
    std::set<std::string> names;
    for (const auto& [key, value] : prefs::WithPrefix(prefix)) {
        const std::string rest = key.substr(prefix.size());
        const size_t dot = rest.rfind('.');
        if (dot != std::string::npos && rest.substr(dot) == ".slots") names.insert(rest.substr(0, dot));
    }
    return { names.begin(), names.end() };
}

bool SaveInputProfile(const std::string& name, const ControllerConfig& cfg) {
    if (name.empty()) return false;
    Store(ProfilePrefix(cfg.type, name), cfg);
    return true;
}

bool LoadInputProfile(const std::string& name, EmulatedController type, ControllerConfig& out) {
    if (name.empty() || !prefs::Get(ProfilePrefix(type, name) + "slots")) return false;
    out = Fetch(ProfilePrefix(type, name), type);
    return true;
}

bool DeleteInputProfile(const std::string& name, EmulatedController type) {
    if (name.empty()) return false;
    const std::string prefix = ProfilePrefix(type, name);
    if (!prefs::Get(prefix + "slots")) return false;
    for (const char* k : { "classic", "nunchuk", "pointer", "pad", "device", "slots" }) prefs::Remove(prefix + k);
    return true;
}

} // namespace app
