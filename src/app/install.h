#pragma once
#include <filesystem>
#include "host/platform.h"
#include <cstdio>
#include <cerrno>
#include <system_error>

namespace app {
// Install on the same volume. A failed exchange leaves the live console intact.
inline std::error_code InstallSystem(const std::filesystem::path& root) {
    const auto staged = root / "system.staging", live = root / "system";
    std::error_code ec;
    if (!std::filesystem::is_directory(staged, ec))
        return ec ? ec : std::make_error_code(std::errc::no_such_file_or_directory);
    if (!std::filesystem::exists(live, ec)) {
        if (!ec) std::filesystem::rename(staged, live, ec);
        return ec;
    }
    auto backup = root / "Previous System";
    for (int i = 2; std::filesystem::exists(backup, ec); ++i)
        backup = root / ("Previous System " + std::to_string(i));
    if (ec) return ec;
    // Rename the incoming folder first so even a crash cannot leave old saves in staging.
    std::filesystem::rename(staged, backup, ec);
    if (!ec && host::SwapPaths(backup.string().c_str(), live.string().c_str()) != 0)
        ec = std::error_code(errno, std::generic_category());
    return ec;
}
}
