#include <unistd.h>
#include <stdlib.h>
#include "host/storage/sector_overlay.h"
#include "host/storage/image_file.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <cstdio>

using namespace host;
namespace fs = std::filesystem;

static bool Check(const std::string& path) {
    using Sector = std::array<uint8_t, 512>;
    Sector a{}, b{}, c{}, result{};
    a.fill(17);
    b.fill(56);
    c.fill(255);
    {
        std::ofstream f(path, std::ios::binary);
        auto emit = [&](uint32_t id, const Sector& data) {
            f.write(reinterpret_cast<const char*>(&id), sizeof(id));
            f.write(reinterpret_cast<const char*>(data.data()), data.size());
        };
        emit(0, a);
        emit(UINT32_MAX, b);
        // Make the last duplicate the first record in a new scan window.
        for (uint32_t id = 2; id < 16384; ++id) emit(id + 1024, a);
        emit(0, c);
    }
    {
        SectorOverlay ov;
        if (!ov.Open(path) || ov.Read(1, result.data()) || !ov.Read(0, result.data()) || result != c) return false;
        if (!ov.Save() || ov.Changed()) return false;
        ov.Write(0, b.data());
        ov.Write(0, a.data());
        ov.Write(1024, c.data());
        if (!ov.Read(16383 + 1024, result.data()) || result != a) return false;
        if (ov.Changed() != 2 || !ov.Read(0, result.data()) || result != a || !ov.Save()) return false;
    }
    {
        SectorOverlay ov;
        if (fs::file_size(path) != 16386 * 516 || !ov.Open(path)) return false;
        if (!ov.Read(0, result.data()) || result != a || !ov.Read(UINT32_MAX, result.data()) || result != b ||
            !ov.Read(1024, result.data()) || result != c) return false;
    }
    std::ofstream(path, std::ios::binary | std::ios::app).put('x');
    SectorOverlay bad;
    if (bad.Open(path) || fs::file_size(path) != 16386 * 516 + 1) return false;
    fs::remove(path);
    SectorOverlay fresh;
    if (!fresh.Open(path) || !fresh.Save() || fs::exists(path)) return false;
    fresh.Write(42, b.data());
    SectorOverlay reload;
    return fresh.Save() && reload.Open(path) && reload.Read(42, result.data()) && result == b;
}

static bool CheckNand(const std::string& path) {
    using Page = std::array<uint8_t, PageImage::kPageBytes>;
    Page base{}, changed{}, result{};
    changed.fill(42);
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(base.data()), base.size());
    const auto overlay = path + ".overlay";
    {
        PageImage nand;
        if (!nand.Open(path, "test")) return false;
        nand.WritePage(0, changed.data());
        nand.Save();
    }
    {
        PageImage nand;
        if (!nand.Open(path, "test")) return false;
        nand.ReadPage(0, result.data());
        if (result != changed) return false;
        // A mount with no changes must not replace a potentially very large overlay.
        const auto old = fs::last_write_time(overlay) - std::chrono::hours(1);
        fs::last_write_time(overlay, old);
        const auto stored = fs::last_write_time(overlay);
        nand.WritePage(0, changed.data());
        nand.Save();
        if (fs::last_write_time(overlay) != stored) return false;
    }
    // A partial page number and a partial payload must both preserve the original file.
    const auto size = fs::file_size(overlay);
    for (int extra : {1, 4, 100}) {
        fs::resize_file(overlay, size + extra);
        PageImage nand;
        if (nand.Open(path, "test") || nand.IsOpen()) return false;
        nand.WritePage(0, base.data());
        nand.Save();
        if (fs::file_size(overlay) != size + extra) return false;
    }
    fs::resize_file(overlay, size);
    PageImage restored;
    if (!restored.Open(path, "test")) return false;
    restored.ReadPage(0, result.data());
    if (result != changed) return false;
    std::ifstream(path, std::ios::binary).read(reinterpret_cast<char*>(result.data()), result.size());
    return result == base;
}

int main() {
    std::string dir = (fs::temp_directory_path() / "sectors-XXXXXX").string();
    if (!mkdtemp(dir.data())) return 1;
    bool ok = Check(dir + "/fixture") && CheckNand(dir + "/nand");
    fs::remove_all(dir);
    return ok ? 0 : 1;
}
