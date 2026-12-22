// What the front end's windows tell each other (src/app/gui). Main thread.
#pragma once
#include <QString>

class QMainWindow;
class QWidget;

namespace app { struct Ui; }

namespace app::gui {

QMainWindow* MainWindow();                 // null before InstallMenus
void RefreshSettingsWindows(Ui& ui);       // Audio, GamePad Connection, Camera & Microphone, if open
void RefreshInputWindow(Ui& ui);
void UpdatePairingStatus();                // the Input window's Sync / Pair button
void CloseAllDialogs();
void DropSettingsWindows();                // the windows go (before the main window, their parent)
void DropInputWindow();
void DropDownloader();
void DropAbout();
// The UI's state, for the control pipe's uiopen/uishot: a menu bar action by its name.
QWidget* FindWidget(const QString& name);  // any widget of the program's windows, by object name

}
