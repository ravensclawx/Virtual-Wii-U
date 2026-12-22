#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <unordered_map>
#include "host/storage/sector_overlay.h"

// What the console's storage chips hold, kept in files on the host. A dump is never written to:
// what the console writes is kept apart and saved next to the dump as "<dump>.overlay".

namespace host {

// The contents of a NAND flash chip: a dump of 2112-byte pages (2048 data + 64 spare), and the
// pages written since, held in memory and saved whole.
class PageImage {
public:
    static constexpr size_t kPageBytes = 2112;

    // `what` is the dump's name in the messages ("SLC", "SLCCMPT").
    bool Open(const std::string& path, const char* what);
    bool IsOpen() const { return file_.is_open(); }
    // A page neither written nor in the dump reads as erased (0xFF).
    void ReadPage(uint32_t page, uint8_t out[kPageBytes]);
    void WritePage(uint32_t page, const uint8_t in[kPageBytes]);
    // Writes the changed pages to the overlay file; nothing if there are none or no dump was opened.
    void Save();

private:
    std::ifstream file_;
    uint32_t totalPages_ = 0;
    std::string overlayPath_;
    bool changed_ = false;   // loaded pages alone never trigger a rewrite
    std::unordered_map<uint32_t, std::array<uint8_t, kPageBytes>> dirty_;
};

// The contents of an eMMC card: an image of 512-byte sectors, read-only, and a SectorOverlay of
// what was written.
class SectorImage {
public:
    ~SectorImage();
    enum class Opened { Ok, NoImage, NoOverlay };
    Opened Open(const std::string& path);
    uint32_t Sectors() const { return totalSectors_; }
    // A sector neither written nor in the image reads as zeros.
    void ReadSector(uint32_t sector, uint8_t out[512]);
    void WriteSector(uint32_t sector, const uint8_t in[512]) { overlay_.Write(sector, in); }
    bool Save() const { return overlay_.Save(); }
    size_t Changed() const { return overlay_.Changed(); }

private:
    SectorOverlay overlay_;
    std::ifstream file_;
    // The image mapped read-only (a multi-block read is then one copy per sector straight into guest
    // memory); null if the mapping failed, and the file stream is used.
    const uint8_t* img_ = nullptr;
    size_t imgBytes_ = 0;
    uint32_t totalSectors_ = 0;
};

} // namespace host
