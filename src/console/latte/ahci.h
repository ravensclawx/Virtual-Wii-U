#pragma once
#include <cstdint>
#include <unordered_map>

namespace console {

class Bus;
class DiscDrive;

// Latte's AHCI SATA controller (0x0D160400..0x0D1605FF), one port, with the disc drive (console/disc_drive.h)
// on it. Offsets are the AHCI standard's: 0x00 CAP, 0x04 GHC, 0x08 IS, 0x0C PI, 0x10 VS, and port 0 from 0x100
// (0x100 PxCLB, 0x108 PxFB, 0x110 PxIS, 0x118 PxCMD, 0x120 PxTFD, 0x124 PxSIG, 0x128 PxSSTS, 0x138 PxCI).
// A command issued is carried out at once: the controller reads the command table from memory, hands the
// command (with the data the host sends, gathered from the table's memory regions) to the drive, and writes
// the drive's data, the byte count and the answering FIS back to memory.
class Ahci {
public:
    Ahci(Bus& bus, DiscDrive& drive) : bus_(bus), drive_(drive) {}
    uint32_t Read32(uint32_t offset);
    void Write32(uint32_t offset, uint32_t val);
    // The controller's interrupt line: the port has something to report and interrupts are enabled.
    bool Interrupt() const;

private:
    Bus& bus_;
    DiscDrive& drive_;
    std::unordered_map<uint32_t, uint32_t> regs_; // by offset
    uint32_t tfd_ = 0x50;                         // DRDY | DSC
};

} // namespace console
