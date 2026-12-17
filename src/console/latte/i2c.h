#pragma once
#include <cstdint>

namespace console {

class HdmiTransmitter;
class Smc;

// Latte's two I2C masters. Each sends or receives one byte per start and completes at once.

// The Espresso's master (0x0D000250..0x0D000267), with the HDMI transmitter (console/hdmi_transmitter.h) on its
// bus. Offsets: 0x00 clock, 0x04 data out (bit 8 = stop after this byte), 0x08 control (bit 0 = start),
// 0x0C data in (bits 23..16 = bytes waiting, bits 7..0 = byte), 0x10 interrupt mask, 0x14 interrupt status
// (write one to clear).
class I2cPpc {
public:
    explicit I2cPpc(HdmiTransmitter& hdmi) : hdmi_(hdmi) {}
    uint32_t Read32(uint32_t offset);
    enum : unsigned {
        kTransferDone = 1,  // the master's own interrupt (Latte interrupt 45: LT_INTSR bit 13 of each Espresso core)
        kDeviceLine = 2,    // the transmitter raised its interrupt line (Espresso GPIO pin 4)
    };
    // Returns the k... flags above.
    unsigned Write32(uint32_t offset, uint32_t val);

private:
    HdmiTransmitter& hdmi_;
    uint32_t clock_ = 0, dataOut_ = 0, ctrl_ = 0, intMask_ = 0, intStatus_ = 0;
    uint8_t  dev_ = 0;
    bool     readMode_ = false;
    bool     expectAddr_ = true;
    bool     expectReg_ = false;
    uint8_t  reg_ = 0;
    uint8_t  rxFifo_[16]{};
    uint32_t rxHead_ = 0;
    uint32_t rxTail_ = 0;
};

// Starbuck's master (0x0D800570..0x0D800587), with the power controller (console/smc.h) on its bus. Offsets as
// above. ASSUMPTION: the bytes go as on the Espresso's master (address, then the register, then data; a read is
// a new start with the read bit and returns the bytes from the register last named).
class I2cSmc {
public:
    explicit I2cSmc(Smc& smc) : smc_(smc) {}
    uint32_t Read32(uint32_t offset);
    // Returns true if the master's interrupt (Latte interrupt 44: LT_INTSR_ALLX_ARM_1 bit 14) should be raised.
    bool Write32(uint32_t offset, uint32_t val);

private:
    Smc& smc_;
    uint32_t clock_ = 0, dataOut_ = 0, ctrl_ = 0, intMask_ = 0, intStatus_ = 0;
    bool readMode_ = false, expectAddr_ = true, expectReg_ = false;
    uint8_t reg_ = 0;
    uint8_t rxFifo_[64]{};          // (the driver reads up to 64 bytes in one transfer)
    uint32_t rxHead_ = 0, rxTail_ = 0;
    uint8_t rxOut_ = 0;             // the byte the next read gives
};

} // namespace console
