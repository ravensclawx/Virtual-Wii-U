#pragma once
#include <cstdint>
#include <string>
#include "console/nand_flash.h"

namespace console {

class Bus;

// Starbuck / Latte SLC NAND Flash Controller (0x0D010000..0x0D01001C, mirrored at 0x0D810000).
// The two flash chips it drives are console::NandFlash; their contents are files on the Mac
// (host::PageImage).
class NandController {
public:
    explicit NandController(Bus& bus);
    ~NandController();

    bool LoadSLC(const std::string& slcPath);
    bool LoadSLCCMPT(const std::string& slccmptPath);
    void SaveOverlays() const;
    NandFlash& Slc() { return slc_; }   // bank 1, the system flash

    uint32_t Read32(uint32_t offset);
    // Returns true if NAND IRQ (bit 1 of LT_INTSR_ALLX_ARM_0) should be raised
    bool Write32(uint32_t offset, uint32_t val);

private:
    NandFlash& Selected(); // the chip the bank register selects
    void ReadPage(uint32_t pageIdx, uint8_t out[2112]);
    void WritePage(uint32_t pageIdx, const uint8_t in[2112]);

    Bus& bus_;
    NandFlash slc_;     // bank 1: the Wii U's system flash
    NandFlash slccmpt_; // bank 0: the Wii mode's flash

    uint32_t ctrl_ = 0;
    uint32_t conf_ = 0;
    uint32_t addr1_ = 0;
    uint32_t addr2_ = 0;
    uint32_t dataBuf_ = 0;
    uint32_t eccBuf_ = 0;
    uint32_t bank_ = 0;
    uint32_t pendingPage_ = 0;
    uint32_t cmdLogCount_ = 0;

    // Latte 8-slot Multi-Page NAND DMA Engine (0x0D010030 trigger + 8x24-byte descriptors at 0x40..0xFC)
    uint32_t multiCtrl_ = 0;
    uint32_t multiRegs_[64] = {}; // covers offsets 0x00..0xFC (words 0..63)
};

} // namespace console
