#include "console/latte/i2c.h"
#include "console/hdmi_transmitter.h"
#include "console/smc.h"
#include "debug/switches.h"
#include <cstdio>

namespace console {

uint32_t I2cPpc::Read32(uint32_t offset) {
    switch (offset) {
    case 0x00: return clock_;
    case 0x04: return dataOut_;
    case 0x08: return ctrl_;
    case 0x0C: { // LT_I2C_PPC_READ_DATA: bits[23:16]=RX FIFO byte count, bits[7:0]=data byte
        uint8_t b = 0;
        if (rxHead_ != rxTail_) {
            b = rxFifo_[rxHead_ & 15u];
            rxHead_++;
        }
        return 0x00100000u | uint32_t(b);
    }
    case 0x10: return intMask_;
    case 0x14: return intStatus_;
    default: return 0;
    }
}

unsigned I2cPpc::Write32(uint32_t offset, uint32_t val) {
    switch (offset) {
    case 0x00: // LT_I2C_PPC_CLOCK: reset I2C state machine on re-init
        clock_ = val;
        expectAddr_ = true;
        expectReg_ = false;
        rxHead_ = rxTail_ = 0;
        return 0;
    case 0x04: dataOut_ = val; return 0;
    case 0x10: intMask_ = val; return 0;
    case 0x08: { // LT_I2C_PPC_CTRL (PPC AVE/HDMI I2C master): bit 0 = start/busy
        unsigned raised = 0;
        ctrl_ = val & ~1u;
        if (val & 1u) {
            uint32_t d = dataOut_;
            uint8_t byte = uint8_t(d & 0xFFu);
            bool stop = (d & 0x100u) != 0;
            if (expectAddr_) {
                dev_ = byte >> 1;
                readMode_ = (byte & 1u) != 0;
                expectAddr_ = false;
                expectReg_ = !readMode_;
            } else if (readMode_) {
                const uint8_t outByte = hdmi_.Read(dev_, reg_);
                rxFifo_[rxTail_ & 15u] = outByte;
                rxTail_++;
                reg_++;
            } else if (expectReg_) {
                reg_ = byte;
                expectReg_ = false;
            } else {
                if (hdmi_.Write(dev_, reg_, byte)) raised |= kDeviceLine; // AVE-HD is wired to PPC GPIO 4, routed through IRQ 10.
                reg_++;
            }
            if (stop) expectAddr_ = true;
            intStatus_ |= (intMask_ ? (intMask_ & 0x03u) : 0x01u); // LT_I2C_PPC_INTSR: ACK/done
            raised |= kTransferDone; // Latte IRQ 45 = I2C_PPC
        }
        return raised;
    }
    case 0x14: // LT_I2C_PPC_INTSR (W1C)
        intStatus_ &= ~val;
        return 0;
    default: return 0;
    }
}

uint32_t I2cSmc::Read32(uint32_t offset) {
    switch (offset) {
    case 0x00: return clock_;
    case 0x04: return dataOut_;
    case 0x08: return ctrl_;
    case 0x0C: {
        // LT_I2C_READ_DATA: bits 23..16 the number of bytes received, bits 7..0 a byte. IOSU's driver
        // (0xe600d5c8) reads it once to compare the number with what it asked for, then once for each byte: the
        // first read's byte is not used. So the byte a read gives is the one the read before it fetched.
        // ASSUMPTION: that this is how the register behaves (an output stage one read behind the queue); the
        // number given is that of the bytes not yet fetched.
        const uint32_t v = uint32_t((rxTail_ - rxHead_) & 0xFFu) << 16 | rxOut_;
        if (rxHead_ != rxTail_) { rxOut_ = rxFifo_[rxHead_ & 63u]; rxHead_++; }
        return v;
    }
    case 0x10: return intMask_;
    case 0x14: return intStatus_;
    default: return 0;
    }
}

bool I2cSmc::Write32(uint32_t offset, uint32_t val) {
    static const bool trace = debug::Value("smc.trace") != nullptr;
    switch (offset) {
    case 0x00: clock_ = val; expectAddr_ = true; rxHead_ = rxTail_ = 0; return false;
    case 0x04: dataOut_ = val; return false;
    case 0x08: // LT_I2C_CTRL (SMC I2C master): bit 0 = start/busy
        ctrl_ = val & ~1u;
        if (val & 1u) {
            const uint8_t byte = uint8_t(dataOut_);
            const bool stop = (dataOut_ & 0x100u) != 0;
            if (expectAddr_) {
                readMode_ = (byte & 1u) != 0;
                expectAddr_ = false;
                expectReg_ = !readMode_;
                if (trace) std::printf("[SMC-I2C] address %02x %s\n", byte >> 1, readMode_ ? "read" : "write");
            } else if (readMode_) {
                const uint8_t in = smc_.Read(reg_++);
                rxFifo_[rxTail_ & 63u] = in; rxTail_++;
            } else if (expectReg_) {
                reg_ = byte; expectReg_ = false;
                if (stop) smc_.Command(byte);   // one byte and nothing after it: a command (smc.h)
            } else {
                smc_.Write(reg_++, byte);
            }
            if (stop) expectAddr_ = true;
            intStatus_ |= (intMask_ & 0x03u); // LT_I2C_INTSR: bit 0/1 = transfer complete (ACK)
            return true;                      // IRQ 44 (IRQ1 bit 14) = Latte I2C (SMC)
        }
        return false;
    case 0x10: intMask_ = val; return false;
    case 0x14: // LT_I2C_INTSR (Write-1-to-clear)
        intStatus_ &= ~val;
        return false;
    default: return false;
    }
}

} // namespace console
