#pragma once

namespace app::gui {

// Main thread only. Reading the current macOS grants never requests access.
struct GamePadAccess {
    bool camera = false;
    bool microphone = false;
};
GamePadAccess CurrentGamePadAccess();
void ShowGamePadAccess(bool firstRun);

} // namespace app::gui
