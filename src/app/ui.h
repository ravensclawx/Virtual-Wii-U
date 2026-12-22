// The windowed front end (Qt Widgets, src/app/gui): the main window with its menu bar and toolbar around the view of
// the screens, the Input, Audio, GamePad Connection, Camera & Microphone, Install System Software and About windows,
// and alerts. The Qt version of the macOS app's (src/app/gui/*.mm at the tag macos-final). Main thread only.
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
    bool closeRequested = false;      // the main window was closed (or Quit chosen): turn the console off, then stop
    double padPowerUntil = 0;         // the GamePad's POWER button is held until this host time (seconds)
};

void InstallMenus(Ui& ui);            // makes the main window (menu bar, toolbar, the view); not shown yet
void ShowMainWindow(Ui& ui);
void CloseMainWindow();               // once the machine has stopped: the windows go
void ApplySettings(Ui& ui);           // pushes Settings + InputConfig to audio/window/hardware, saves, refreshes open dialogs
void RefreshOpenWindows(Ui& ui);      // refreshes the Audio, GamePad Connection and Input windows if open
void ShowInputSettings(Ui& ui);
void ShowAudioSettings(Ui& ui);
void ShowNetworkSettings(Ui& ui);
void ShowGamePadAccess(Ui& ui);       // Camera & Microphone
void ShowDownloader(Ui& ui);          // Install System Software (into the folder in use, then restart)
void ShowAbout();
// The installer at the first start, when the data folder has no system software: modal. True once it is installed
// in `folder`.
bool RunSetup(std::string& folder);
void ShowStorageError(const std::string& image);
void ShowAlert(const std::string& title, const std::string& text);
void UpdateToolbar(Ui& ui, bool stopping);
void PadVolumeStep(Ui& ui, int steps);  // the GamePad's volume slider moved by keys or the menu; kept in the settings
double HostSeconds();
// A command of the control pipe for the front end (app/control.h: "ui..."), to see and work its windows.
void UiCommand(Ui& ui, const std::string& line);

} // namespace app
