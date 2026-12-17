#pragma once
#include <string>
#include "app/ui.h"

namespace app::gui {

// Opens the non-modal "Install System Software" window from the menu bar.
void ShowDownloaderWindow(Ui& ui);

// Runs the same downloader modally at startup when no console dumps exist yet.
// Returns true with `outFolder` set if provisioning completed.
bool RunDownloaderModal(std::string& outFolder);

} // namespace app::gui
