#pragma once
#include <cstdint>
#include "host/storage/image_file.h"

namespace console {

// One of the console's two SLC NAND flash chips (Samsung, 512 MiB, large page): what the chip is and
// what it does with a page. Its contents are kept by host::PageImage. The command and address bytes
// reach the chip through the NAND controller (console/latte/nand.h), which also holds the page
// address between a command's two halves.
class NandFlash {
public:
    static constexpr uint32_t kDataBytes = 2048;   // a page's data
    static constexpr uint32_t kSpareBytes = 64;    // and its spare area
    static constexpr uint32_t kPageBytes = kDataBytes + kSpareBytes;
    static constexpr uint32_t kPagesPerBlock = 64; // 128 KiB erase blocks

    // The chip's command bytes.
    enum Command : uint8_t {
        kRead1 = 0x00, kRead2 = 0x30,
        kProgram1 = 0x80, kProgram2 = 0x10, kRandomInput = 0x85,
        kErase1 = 0x60, kErase2 = 0xD0,
        kReadStatus = 0x70, kReadId = 0x90, kReset = 0xFF,
    };

    // Read ID (EC DC 10 95 54: Samsung 512MB SLC NAND)
    static constexpr uint8_t kId[8] = { 0xEC, 0xDC, 0x10, 0x95, 0x54, 0x00, 0x00, 0x00 };
    // Read Status (0xE0 = Ready, Not Write Protected, Pass)
    uint8_t Status() const { return 0xE0; }

    void ReadPage(uint32_t page, uint8_t out[kPageBytes]) { contents_.ReadPage(page, out); }
    void ProgramPage(uint32_t page, const uint8_t in[kPageBytes]) { contents_.WritePage(page, in); }
    // Erases the block the page lies in.
    void EraseBlock(uint32_t page);

    host::PageImage& Contents() { return contents_; }
    const host::PageImage& Contents() const { return contents_; }

private:
    host::PageImage contents_;
};

} // namespace console
