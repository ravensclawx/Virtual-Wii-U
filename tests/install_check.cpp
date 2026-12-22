#include "host/posix.h"
#include "app/install.h"
#include <fstream>

int main() {
    namespace fs = std::filesystem;
    std::string name = (fs::temp_directory_path() / "virtual_wii_u_check_XXXXXX").string();
    if (!mkdtemp(name.data())) return 1;
    fs::path root(name);
    for (int i = 0; i < 3; i++) {
        fs::create_directory(root / "system.staging");
        std::ofstream(root / "system.staging" / std::to_string(i)) << i;
        if (app::InstallSystem(root)) return 2;
    }
    if (!app::InstallSystem(root)) return 3;
    if (!fs::exists(root / "system/2") || !fs::exists(root / "Previous System/0") ||
        !fs::exists(root / "Previous System 2/1")) return 4;
    fs::remove_all(root);
}
