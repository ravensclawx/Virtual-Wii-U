#include "host/storage/image_file.h"
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>

namespace host {

static void LoadNandOverlayFile(const std::string& path, std::unordered_map<uint32_t, std::array<uint8_t, 2112>>& map) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return;
    uint32_t pageIdx = 0;
    std::array<uint8_t, 2112> buf{};
    while (f.read(reinterpret_cast<char*>(&pageIdx), sizeof(pageIdx)) &&
           f.read(reinterpret_cast<char*>(buf.data()), 2112)) {
        map[pageIdx] = buf;
    }
    if (!map.empty()) {
        std::printf("[NAND] Loaded persistent delta overlay %s (%zu dirty pages)\n", path.c_str(), map.size());
    }
}

static void SaveNandOverlayFile(const std::string& path, const std::unordered_map<uint32_t, std::array<uint8_t, 2112>>& map) {
    if (path.empty() || map.empty()) return;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return;
    for (const auto& [pageIdx, buf] : map) {
        f.write(reinterpret_cast<const char*>(&pageIdx), sizeof(pageIdx));
        f.write(reinterpret_cast<const char*>(buf.data()), 2112);
    }
    std::printf("[NAND] Saved persistent delta overlay %s (%zu dirty pages)\n", path.c_str(), map.size());
}

bool PageImage::Open(const std::string& path, const char* what) {
    file_.open(path, std::ios::binary | std::ios::ate);
    if (!file_.is_open()) {
        std::fprintf(stderr, "[NAND] Failed to open %s image: %s\n", what, path.c_str());
        return false;
    }
    auto sz = file_.tellg();
    totalPages_ = uint32_t(sz / 2112);
    std::printf("[NAND] Mounted %s image (%s, %u pages / %llu MiB)\n",
                what, path.c_str(), totalPages_, (unsigned long long)(sz / (1024 * 1024)));
    overlayPath_ = path + ".overlay";
    LoadNandOverlayFile(overlayPath_, dirty_);
    return true;
}

void PageImage::Save() const {
    SaveNandOverlayFile(overlayPath_, dirty_);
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
    auto& buf = dirty_[pageIdx];
    std::memcpy(buf.data(), in, 2112);
}

SectorImage::Opened SectorImage::Open(const std::string& imgPath) {
    file_.open(imgPath, std::ios::binary | std::ios::ate);
    if (!file_.is_open()) return Opened::NoImage;
    uint64_t sz = (uint64_t)file_.tellg();
    totalSectors_ = uint32_t(sz / 512ull);
    if (int fd = ::open(imgPath.c_str(), O_RDONLY); fd >= 0) {
        void* m = sz ? mmap(nullptr, size_t(sz), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
        ::close(fd);
        if (m != MAP_FAILED) { img_ = static_cast<const uint8_t*>(m); imgBytes_ = size_t(sz); }
    }
    if (!overlay_.Open(imgPath + ".overlay")) {
        file_.close();
        return Opened::NoOverlay;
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
