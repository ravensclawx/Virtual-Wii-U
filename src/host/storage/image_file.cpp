#include "host/storage/image_file.h"
#include "host/posix.h"
#include "host/storage/atomic_file.h"
#include <cstdio>
#include <cstring>

namespace host {

static bool LoadNandOverlayFile(const std::string& path, std::unordered_map<uint32_t, std::array<uint8_t, 2112>>& map) {
    // Only a missing overlay means a fresh console. Never publish a partial load on shutdown.
    const auto file = Utf8Path(path);
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(file, ec);
    if (status.type() == std::filesystem::file_type::not_found) return true;
    if (ec || !std::filesystem::is_regular_file(file, ec)) return false;
    std::ifstream f(file, std::ios::binary);
    if (!f) return false;
    uint32_t pageIdx = 0;
    std::array<uint8_t, PageImage::kPageBytes> buf{};
    for (;;) {
        if (!f.read(reinterpret_cast<char*>(&pageIdx), sizeof(pageIdx))) {
            if (f.eof() && !f.bad() && f.gcount() == 0) break;
            return false;
        }
        if (!f.read(reinterpret_cast<char*>(buf.data()), buf.size())) return false;
        map[pageIdx] = buf;
    }
    if (!map.empty()) {
        std::printf("[NAND] Loaded persistent delta overlay %s (%zu dirty pages)\n", path.c_str(), map.size());
    }
    return true;
}

static bool SaveNandOverlayFile(const std::string& path, const std::unordered_map<uint32_t, std::array<uint8_t, 2112>>& map) {
    if (path.empty() || map.empty()) return false;
    if (!WriteAtomic(path, [&](std::ofstream& f) {
        for (const auto& [pageIdx, buf] : map) {
            f.write(reinterpret_cast<const char*>(&pageIdx), sizeof(pageIdx));
            f.write(reinterpret_cast<const char*>(buf.data()), buf.size());
        }
    })) {
        std::fprintf(stderr, "[NAND] Could not save %s. Previous overlay retained.\n", path.c_str());
        return false;
    }
    std::printf("[NAND] Saved persistent delta overlay %s (%zu dirty pages)\n", path.c_str(), map.size());
    return true;
}

bool PageImage::Open(const std::string& path, const char* what) {
    if (file_.is_open()) return false;
    file_.open(Utf8Path(path), std::ios::binary | std::ios::ate);
    if (!file_.is_open()) {
        std::fprintf(stderr, "[NAND] Failed to open %s image: %s\n", what, path.c_str());
        return false;
    }
    auto sz = file_.tellg();
    const std::string overlay = path + ".overlay";
    if (!LoadNandOverlayFile(overlay, dirty_)) {
        std::fprintf(stderr, "[NAND] Unreadable or incomplete overlay: %s. Refusing mount.\n", overlay.c_str());
        file_.close();
        dirty_.clear();
        return false;
    }
    overlayPath_ = overlay;
    totalPages_ = uint32_t(sz / 2112);
    std::printf("[NAND] Mounted %s image (%s, %u pages / %llu MiB)\n",
                what, path.c_str(), totalPages_, (unsigned long long)(sz / (1024 * 1024)));
    return true;
}

void PageImage::Save() {
    if (changed_ && SaveNandOverlayFile(overlayPath_, dirty_)) changed_ = false;
}

void PageImage::ReadPage(uint32_t pageIdx, uint8_t out[kPageBytes]) {
    auto it = dirty_.find(pageIdx);
    if (it != dirty_.end()) {
        std::memcpy(out, it->second.data(), 2112);
        return;
    }
    if (file_.is_open() && pageIdx < totalPages_) {
        file_.seekg(uint64_t(pageIdx) * 2112ull);
        file_.read(reinterpret_cast<char*>(out), 2112);
        return;
    }
    std::memset(out, 0xFF, 2112);
}

void PageImage::WritePage(uint32_t pageIdx, const uint8_t in[kPageBytes]) {
    auto [it, inserted] = dirty_.try_emplace(pageIdx);
    auto& buf = it->second;
    if (!inserted && std::memcmp(buf.data(), in, buf.size()) == 0) return;
    std::memcpy(buf.data(), in, buf.size());
    changed_ = true;
}

SectorImage::~SectorImage() {
    if (img_) munmap(const_cast<uint8_t*>(img_), imgBytes_);
}

SectorImage::Opened SectorImage::Open(const std::string& imgPath) {
    if (file_.is_open()) return Opened::NoImage;
    file_.open(imgPath, std::ios::binary | std::ios::ate);
    if (!file_.is_open()) return Opened::NoImage;
    if (!overlay_.Open(imgPath + ".overlay")) {
        file_.close();
        return Opened::NoOverlay;
    }
    uint64_t sz = (uint64_t)file_.tellg();
    totalSectors_ = uint32_t(sz / 512ull);
    if (int fd = ::open(imgPath.c_str(), O_RDONLY); fd >= 0) {
        void* m = sz ? mmap(nullptr, size_t(sz), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
        ::close(fd);
        if (m != MAP_FAILED) { img_ = static_cast<const uint8_t*>(m); imgBytes_ = size_t(sz); }
    }
    return Opened::Ok;
}

void SectorImage::ReadSector(uint32_t sector, uint8_t out[512]) {
    if (overlay_.Read(sector, out)) return;
    if (img_ && sector < totalSectors_) {
        std::memcpy(out, img_ + size_t(sector) * 512u, 512);
        return;
    }
    if (file_.is_open() && sector < totalSectors_) {
        file_.seekg(uint64_t(sector) * 512ull);
        file_.read(reinterpret_cast<char*>(out), 512);
        return;
    }
    std::memset(out, 0, 512);
}

} // namespace host
