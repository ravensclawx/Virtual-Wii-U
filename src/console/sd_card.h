#pragma once
// An SD memory card for the console's front slot: how a memory card (SD / SDHC / SDXC, Physical Layer
// Specification 2.00 and later) answers the commands on its bus, with its states, its registers and its
// sectors, which are an image file on the host.
//
// STAND-IN (PHILOSOPHY.md rule 6): no particular card is modelled, and there is no controller chip or flash
// behind the bus: every command is done at once and the card is never busy.
// ASSUMPTIONS: the identity in the CID register is made up; images up to 2 GiB use byte addresses and
// CSD version 1. Larger images use block addresses and CSD version 2. Only 512-byte sectors
// are transferred. Capacity is rounded down to a whole 512 KiB; the card is ready at the first ACMD41 that names a
// voltage; it offers the 3.3 V signalling of version 2.00 only (default and high speed, no UHS-I), and has
// no SET_BLOCK_COUNT (CMD23), no lock (CMD42 does nothing) and no SPI mode. A file that cannot be written
// is a card whose permanent write protection is set (and whose lock switch is down: the slot reports that).
// The bus has no cyclic checks here: the host controller model never sees a damaged frame.
#include <cstdint>
#include <string>
#include <vector>
#include "console/emmc.h"
#include "host/storage/disk_image.h"

namespace console {

class SdCard {
public:
    ~SdCard() { Close(); }
    bool Open(const std::string& imageFile);
    void Close();
    bool HasImage() const { return disk_.IsOpen(); }
    bool WriteProtected() const { return disk_.ReadOnly(); }
    uint32_t Sectors() const { return sectors_; }

    bool HighCapacity() const { return sectors_ > 0x400000u; }
    uint32_t SectorAddress(uint32_t argument) const { return HighCapacity() ? argument : argument / 512; }

    // The card loses its supply: it starts again in the idle state.
    void PowerCycle();
    // One command with its argument. The answer has the same shape as the eMMC card's (console/emmc.h);
    // Data::Bytes means the card sends the register in Bytes().
    Emmc::Answer Command(uint8_t cmd, uint32_t arg);
    const std::vector<uint8_t>& Bytes() const { return bytes_; }
    // The data phase of the read and write commands: `count` 512-byte sectors from `sector` on.
    bool Read(uint32_t sector, uint32_t count, uint8_t* out) { return disk_.Read(sector, count, out); }
    bool Write(uint32_t sector, uint32_t count, const uint8_t* in) { written_ += count; return disk_.Write(sector, count, in); }
    void Flush() { disk_.Flush(); }
    // True while Close() is writing console changes back to the synced host folder (or shortly after).
    static bool IsFolderSyncActive();

    bool trace = false;

private:
    enum State : uint32_t { Idle, Ready, Ident, Stby, Tran, Data, Rcv, Prg, Dis, Inactive };
    uint32_t Status();                       // the card status word; the error bits are cleared by reading
    void Register(Emmc::Answer& a, const uint8_t reg[16]) const;
    void Cid(uint8_t out[16]) const;
    void Csd(uint8_t out[16]) const;
    Emmc::Answer Application(uint8_t cmd, uint32_t arg);

    host::DiskImage disk_;
    std::string syncFolder_;
    std::string syncImage_;
    uint32_t sectors_ = 0;
    State state_ = Idle;
    uint16_t rca_ = 0;
    bool appCmd_ = false, highSpeed_ = false, fourBit_ = false, ifCond_ = false;
    uint32_t errors_ = 0;                    // status bits waiting to be reported
    uint32_t eraseFrom_ = 0, eraseTo_ = 0;
    uint32_t written_ = 0;                   // sectors written by the last write command (ACMD22)
    std::vector<uint8_t> bytes_;
};

} // namespace console
