#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "console/emmc.h"
#include "console/sd_card.h"

namespace console {

class Bus;

// Starbuck / Latte SDHCI Controller (eMMC MLC at 0x0D100000, SD slots at 0x0D070000 / 0x0D110000).
// The card soldered to a controller is console::Emmc (a controller whose card has no image has none); its
// contents are a file on the host (host::SectorImage). A slot can instead be given an SD card
// (console::SdCard) that goes in and comes out while the console runs: the controller then reports the
// card-detect switch and raises its insertion and removal interrupts.
// Data moves by SDMA, all of a command's blocks at once, or, for a card in a slot when the host has not
// asked for DMA, through the buffer data port a block at a time.
class SdhciController {
public:
    SdhciController(Bus& bus, const char* name);
    ~SdhciController();

    bool MountImage(const std::string& imgPath);
    void SaveOverlay() const;

    uint32_t Read32(uint32_t offset);
    // Returns true if controller interrupt line should be asserted
    bool Write32(uint32_t offset, uint32_t val);
    bool HasIRQ() const { return (intStatus_ & intStatusEn_ & intSignalEn_) != 0; }

    // A card pushed into the slot (it stays the caller's), or, with null, pulled out.
    void SetCard(SdCard* card);
    bool trace = false;

private:
    void ExecuteCommand(uint16_t cmdReg, uint16_t xferMode);
    void CommandForSlot(uint16_t cmdReg, uint16_t xferMode);
    void FinishPioWrite();
    bool CardPresent() const { return sd_ || card_.Present(); }

    Bus& bus_;
    const char* name_;
    Emmc card_;

    uint32_t sdmaAddr_ = 0;
    uint32_t blkSizeCount_ = 0;
    uint32_t arg_ = 0;
    uint32_t xferCmd_ = 0;
    uint32_t resp_[4] = {};
    uint32_t hostCtrl_ = 0;
    uint32_t clkCtrl_ = 0;
    uint32_t intStatus_ = 0;
    uint32_t intStatusEn_ = 0;
    uint32_t intSignalEn_ = 0;
    uint32_t cmdLogCount_ = 0;

    SdCard* sd_ = nullptr;          // the card in the slot, if this controller has a slot and it is not empty
    // A transfer through the buffer data port (offset 0x20).
    std::vector<uint8_t> pio_;
    size_t pioPos_ = 0;
    uint32_t pioBlock_ = 512, pioSector_ = 0;
    enum class Pio { None, Read, Write } pioDir_ = Pio::None;
    bool pioSectors_ = false;       // a write of sectors (not of a register)
};

} // namespace console
