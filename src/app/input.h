// Rebindable input configuration for the emulated controllers (Wii U GamePad, Wii U Pro Controller,
// Wii Remote + Nunchuk). Kept in settings.ini (app/prefs.h) with named per-controller profiles.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace app {

enum class EmulatedController : int {
    GamePad = 0,
    ProController = 1,
    WiiRemote = 2,
};

namespace pad_ctrl {
enum : int {
    A = 0, B, X, Y,
    L, R, ZL, ZR,
    Plus, Minus, Home,
    DpadUp, DpadDown, DpadLeft, DpadRight,
    LStickUp, LStickDown, LStickLeft, LStickRight, LStickClick,
    RStickUp, RStickDown, RStickLeft, RStickRight, RStickClick,
    Power, Tv, Sync, VolDown, VolUp,
    Count
};
}

namespace pro_ctrl {
enum : int {
    A = 0, B, X, Y,
    L, R, ZL, ZR,
    Plus, Minus, Home,
    DpadUp, DpadDown, DpadLeft, DpadRight,
    LStickUp, LStickDown, LStickLeft, LStickRight, LStickClick,
    RStickUp, RStickDown, RStickLeft, RStickRight, RStickClick,
    Count
};
}

namespace remote_ctrl {
enum : int {
    A = 0, B, One, Two,
    Plus, Minus, Home,
    DpadUp, DpadDown, DpadLeft, DpadRight,
    NunchukC, NunchukZ,
    NunchukUp, NunchukDown, NunchukLeft, NunchukRight,
    Shake,
    Count
};
}

static constexpr int kMaxControls = 32;

// A control bound to something on a host game controller (SDL3 gamepad vocabulary).
struct PadBind {
    enum Kind : uint8_t { None = 0, Button = 1, AxisPlus = 2, AxisMinus = 3 };
    uint8_t kind = None;
    uint8_t index = 0;          // SDL_GamepadButton for Button, SDL_GamepadAxis for the axes
    bool operator==(const PadBind&) const = default;
};

struct ControllerConfig {
    EmulatedController type = EmulatedController::GamePad;
    int classic = 0;               // Pro bindings drive 0 Wii U Pro, 1 Classic, 2 Classic Pro
    bool nunchuk = false;          // Wii Remote Nunchuk attached
    bool mousePointer = true;      // Wii Remote IR pointer from mouse
    std::array<int, kMaxControls> keys{}; // SDL scancodes, zero for unassigned
    std::array<PadBind, kMaxControls> pad{}; // host game controller, beside the key (either works)
    std::string device;            // the host controller that drives it: "" any, else its SDL GUID string

    static ControllerConfig Defaults(EmulatedController type);
};

struct InputConfig {
    EmulatedController active = EmulatedController::GamePad;
    ControllerConfig gamepad = ControllerConfig::Defaults(EmulatedController::GamePad);
    ControllerConfig pro = ControllerConfig::Defaults(EmulatedController::ProController);
    ControllerConfig remote = ControllerConfig::Defaults(EmulatedController::WiiRemote);

    ControllerConfig& For(EmulatedController c) {
        if (c == EmulatedController::ProController) return pro;
        if (c == EmulatedController::WiiRemote) return remote;
        return gamepad;
    }
    const ControllerConfig& For(EmulatedController c) const {
        if (c == EmulatedController::ProController) return pro;
        if (c == EmulatedController::WiiRemote) return remote;
        return gamepad;
    }

    static InputConfig Load();
    void Save() const;
};

// The host's game controllers (SDL3), for the input window. Main thread. They are named by the places of their
// buttons, as on a Nintendo controller: Ⓐ the right face button, Ⓑ the bottom one, Ⓧ the top one, Ⓨ the left one.
struct HostPad { std::string id; std::string name; };   // id: SDL GUID string
std::vector<HostPad> ListHostPads();
// Polls for a button pressed or a stick/trigger pushed past half way on any host controller since the last call;
// true and `out` set when there is one (the input window's "press a button").
bool CaptureHostPad(PadBind& out);
std::string PadBindName(const PadBind& b);   // e.g. "Ⓐ" / "Left Stick Up" / "" for None
// The same, also giving the GUID of the controller it came from (for ControllerConfig::device).
bool CaptureHostPad(PadBind& out, std::string& device);
// The name as written on that controller when one with this GUID is connected ("B" on an Xbox controller,
// "Circle" on a PlayStation one, "LT" / "L2" / "ZL" for the left trigger), else as PadBindName(b).
std::string PadBindName(const PadBind& b, const std::string& device);

int ControlCount(EmulatedController c);
const char* ControlLabel(EmulatedController c, int index);
std::string KeyName(int scancode);


// Named per-controller profiles, kept in settings.ini.
std::vector<std::string> ListInputProfiles(EmulatedController type);
bool SaveInputProfile(const std::string& name, const ControllerConfig& cfg);
bool LoadInputProfile(const std::string& name, EmulatedController type, ControllerConfig& out);
bool DeleteInputProfile(const std::string& name, EmulatedController type);

} // namespace app
