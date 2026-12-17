// The application's menu bar, General Settings window, Input Settings window, and dialogs (AppKit).
// Main thread only.
#pragma once
#include <string>
#include "app/input.h"
#include "app/settings.h"

namespace app {

struct Frontend;
class Window;
class Audio;

// Shared state the menus, General Settings, and Input Settings act on. Changes take effect immediately
// and are saved, except settings noted as taking effect on restart.
struct Ui {
    Settings settings;
    InputConfig input;
    Frontend* frontend = nullptr;
    Window* window = nullptr;
    Audio* audio = nullptr;
    std::string dataFolder;           // the folder in use for this run
    bool restart = false;             // set after installing system software: after the machine stops, start again
    bool applyStagedSystem = false;   // promote system.staging -> system after the running machine stops
    double padPowerUntil = 0;         // the GamePad's POWER button is held until this host time (seconds)
};

void InstallMenus(Ui& ui);            // replaces the menu bar
void ApplySettings(Ui& ui);           // pushes Settings + InputConfig to audio/window/hardware, saves, refreshes open dialogs
void RefreshOpenWindows(Ui& ui);      // refreshes Audio, Network, and Input windows if open
void ShowInputSettings(Ui& ui);
void ShowAudioSettings(Ui& ui);
void ShowNetworkSettings(Ui& ui);
void ShowAlert(const std::string& title, const std::string& text);
void UpdateToolbar(Ui& ui, bool stopping);
void PadVolumeStep(Ui& ui, int steps);  // the GamePad's volume slider moved by keys or the menu; kept in the settings
double HostSeconds();

} // namespace app
