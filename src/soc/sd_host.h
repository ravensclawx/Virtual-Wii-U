#pragma once
// The chip family's SD host controller, the same in the DRH and in the GamePad's system chip (at 0xE0010000,
// interrupt line 2, in both): a standard SD host (SDHCI). The card in the slot is an SDIO card, in both devices
// the Wi-Fi chip. Offsets are from the block's base:
//   0x00 memory address for a transfer by DMA     0x04 block size, 0x06 block count     0x08 argument
//   0x0C transfer mode (bit 0: by DMA), 0x0E command (writing it sends the command)      0x10 response
//   0x20 data port       0x24 present state       0x2C clock control, 0x2F software reset
//   0x30 interrupt status (write 1 to clear; bit 8, the card's interrupt, follows the card), 0x32 error status
//   0x34/0x36 status enable, 0x38/0x3A signal enable                0x40 capabilities, 0xFE version
// The DRH's firmware polls the status and moves data through the port or by DMA; the GamePad's waits for the
// interrupt and uses the port.
//
// ASSUMPTIONS (PHILOSOPHY.md rule 6): a command and its data take no time; the capability word (given by the
// chip model) is made up; the DRH's version is taken to be the GamePad's, 0x8901 (the GamePad firmware's echo
// canceller refuses to start unless 0xE00100FE reads that: 0xa918c); the answers to the commands that find the card (0, 3, 5, 7) are
// those of a two-function SDIO card and are given here, not by the card.
#include "soc/memory.h"
#include "soc/sdio_card.h"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace soc {

class SdHost {
public:
    static constexpr uint32_t kSize = 0x100u;

    // `tag`: the chip's name, for messages.
    SdHost(SdioCard& card, Memory& memory, uint32_t capabilities, const char* tag) : card_(card), mem_(memory), caps_(capabilities), tag_(tag) { Reset(); }
    void Reset();

    // `size` bytes (1, 2 or 4) at byte offset `offset`.
    uint32_t Read(uint32_t offset, int size = 4);
    void Write(uint32_t offset, uint32_t value, int size = 4);

    // The controller's interrupt output: a status bit whose signal is enabled. A level; the interrupt
    // controller latches its edges.
    bool InterruptLine() const { return (Status() & R16(0x38) & 0x7FFFu) || (R16(0x32) & R16(0x3A)); }

private:
    uint16_t R16(uint32_t o) const { return uint16_t(hc_[o] | hc_[o + 1] << 8); }
    uint32_t R32(uint32_t o) const { return uint32_t(R16(o)) | uint32_t(R16(o + 2)) << 16; }
    void W16(uint32_t o, uint16_t v) { hc_[o] = uint8_t(v); hc_[o + 1] = uint8_t(v >> 8); }
    void W32(uint32_t o, uint32_t v) { W16(o, uint16_t(v)); W16(o + 2, uint16_t(v >> 16)); }
    // The interrupt status as it reads: the card's interrupt is a level, the error summary follows the errors.
    uint16_t Status() const {
        uint16_t s = R16(0x30) & 0x7EFFu;
        if (card_.Interrupt() && (R16(0x34) & 0x100u)) s |= 0x100u;
        if (R16(0x32)) s |= 0x8000u;
        return s;
    }
    void Set(uint16_t bits) { W16(0x30, R16(0x30) | bits); }
    void Command();
    void Advance(uint32_t bytes);

    SdioCard& card_;
    Memory& mem_;
    const uint32_t caps_;
    const char* tag_;
    uint8_t hc_[kSize];
    // the data of the command under way
    std::vector<uint8_t> buf_;
    size_t pos_ = 0; uint32_t block_ = 0;
    bool active_ = false, reading_ = false;
    uint32_t fn_ = 0, addr_ = 0;
    bool incr_ = false;
};

} // namespace soc
