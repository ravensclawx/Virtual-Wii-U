#include "console/seeprom.h"

namespace console {

void Seeprom::SetPins(bool cs, bool sk, bool di) {
    const bool prevSk = sk_;
    sk_ = sk;
    if (!cs) {
        reading_ = false;
        writing_ = false;
        cmdBits_ = 0;
        cmdCount_ = 0;
        outBit_ = 0;
        do_ = true; // DO=1 (ready) when idle/after write
    } else if (!prevSk && sk) {
        // Rising edge of SK while CS is high
        if (writing_) {
            writeWord_ = uint16_t((writeWord_ << 1) | (di ? 1u : 0u));
            writeBits_++;
            if (writeBits_ == 16) {
                data_[writeAddr_ * 2]     = uint8_t(writeWord_ >> 8);
                data_[writeAddr_ * 2 + 1] = uint8_t(writeWord_ & 0xFF);
                writing_ = false;
                do_ = true; // ready
            }
        } else if (!reading_) {
            if (cmdCount_ > 0 || di) {
                cmdBits_ = (cmdBits_ << 1) | (di ? 1u : 0u);
                cmdCount_++;
                if (cmdCount_ == 11) {
                    uint32_t op = (cmdBits_ >> 8) & 3u;
                    uint32_t addr = cmdBits_ & 0xFFu;
                    if (op == 2u) { // READ word
                        outWord_ = uint16_t((data_[addr * 2] << 8) | data_[addr * 2 + 1]);
                        reading_ = true;
                        outBit_ = 16;
                        do_ = false; // dummy 0 bit
                    } else if (op == 1u) { // WRITE word (in-memory only!)
                        writing_ = true;
                        writeAddr_ = addr;
                        writeWord_ = 0;
                        writeBits_ = 0;
                    }
                }
            }
        } else if (outBit_ > 0) {
            outBit_--;
            do_ = ((outWord_ >> outBit_) & 1u) != 0;
        }
    }
}

} // namespace console
