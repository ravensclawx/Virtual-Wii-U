// Rebindable input configuration for the emulated controllers (Wii U GamePad, Wii U Pro Controller,
// Wii Remote + Nunchuk). Persisted in macOS preferences alongside named per-controller profiles.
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

struct ControllerConfig {
    EmulatedController type = EmulatedController::GamePad;
    bool nunchuk = false;          // Wii Remote Nunchuk attached
    bool mousePointer = true;      // Wii Remote IR pointer from mouse
    std::array<int, kMaxControls> keys{}; // SDL scancodes, zero for unassigned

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

int ControlCount(EmulatedController c);
const char* ControlLabel(EmulatedController c, int index);
std::string KeyName(int scancode);

// Maps a macOS virtual key code (NSEvent.keyCode / Carbon kVK_*) to SDL_Scancode, or 0 if unknown.
int MacKeyCodeToScancode(uint16_t keyCode);

// Named per-controller profiles stored in macOS preferences.
std::vector<std::string> ListInputProfiles(EmulatedController type);
bool SaveInputProfile(const std::string& name, const ControllerConfig& cfg);
bool LoadInputProfile(const std::string& name, EmulatedController type, ControllerConfig& out);
bool DeleteInputProfile(const std::string& name, EmulatedController type);

} // namespace app
