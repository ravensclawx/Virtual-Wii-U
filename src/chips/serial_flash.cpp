// See serial_flash.h.
#include "chips/serial_flash.h"
#include <cstdio>
#include <cstring>

namespace chips {

namespace {
bool IsProgram(uint8_t c) { return c == 0x02 || c == 0x12; }
}

void SerialFlash::Select(bool active) {
    if (active) return;
    // let go: the command ends
    if (ncmd_ > 0) {
        const uint8_t c = cmd_[0];
        if (data_phase_ && count_) {
            if (IsProgram(c)) {
                if (trace) std::printf("[%s] flash program %06x +%u%s\n", tag_, start_, count_, wel_ ? "" : " (write not enabled: ignored)");
                else if (wel_ && changes_++ < 40) {
                    std::printf("[%s] flash: %u bytes written at %06x:", tag_, count_, start_);
                    for (uint32_t i = 0; i < count_ && i < 16u && start_ + i < data_.size(); i++) std::printf(" %02x", data_[start_ + i]);
                    std::printf("\n");
                }
                wel_ = false;
            } else {
                reads++;
                if (trace) std::printf("[%s] flash read %06x +%u\n", tag_, start_, count_);
                if (onRead) onRead(start_, count_);
            }
        }
        if (c == 0x06) wel_ = true;
        else if (c == 0x04) wel_ = false;
        else if (c == 0xb7) fourByte_ = true;
        else if (c == 0xe9) fourByte_ = false;
    }
    ncmd_ = 0; data_phase_ = false; idPos_ = 0; count_ = 0; complained_ = false;
}

int SerialFlash::AddressBytes(uint8_t c) const {
    if (c == 0x13 || c == 0x0c || c == 0x12 || c == 0x21 || c == 0xdc) return 4;
    return fourByte_ ? 4 : 3;
}

void SerialFlash::Send(uint8_t b) {
    const uint32_t size = uint32_t(data_.size());
    if (data_phase_) {
        if (IsProgram(cmd_[0])) {                // page program data: bits can only be cleared, and it stays in its page
            if (!count_++) start_ = addr_;
            if (wel_ && addr_ < size) { data_[addr_] &= b; dirty_ = true; }
            addr_ = (addr_ & ~0xffu) | ((addr_ + 1) & 0xff);
        }
        return;
    }
    if (ncmd_ < 8) cmd_[ncmd_++] = b;
    const uint8_t c = cmd_[0];
    const int ab = AddressBytes(c);
    auto address = [&] {
        uint32_t a = 0;
        for (int i = 1; i <= ab; i++) a = (a << 8) | cmd_[i];
        if (ab == 3) a |= uint32_t(ear_) << 24;
        return a;
    };
    switch (c) {
    case 0x03: case 0x13: case 0x02: case 0x12:
        if (ncmd_ == 1 + ab) { addr_ = address(); data_phase_ = true; }
        break;
    case 0x0b: case 0x0c:                        // fast read: one more byte before the data
        if (ncmd_ == 2 + ab) { addr_ = address(); data_phase_ = true; }
        break;
    case 0x20: case 0x21: case 0xd8: case 0xdc: case 0x52:
        if (ncmd_ == 1 + ab) {
            const uint32_t sz = (c == 0x20 || c == 0x21) ? 0x1000 : (c == 0x52 ? 0x8000 : 0x10000);
            const uint32_t a = address() & ~(sz - 1);
            if (trace) std::printf("[%s] flash erase %06x +%x%s\n", tag_, a, sz, wel_ ? "" : " (write not enabled: ignored)");
            if (wel_ && a < size) {
                std::memset(data_.data() + a, 0xff, sz < size - a ? sz : size - a); dirty_ = true;
                if (!trace && changes_++ < 40) std::printf("[%s] flash: %x bytes erased at %06x\n", tag_, sz, a);
            }
            wel_ = false;
        }
        break;
    case 0xc5:                                   // the address bits above the third byte
        if (ncmd_ == 2) ear_ = cmd_[1];
        break;
    }
}

uint8_t SerialFlash::Receive() {
    const uint8_t c = ncmd_ ? cmd_[0] : 0xff;
    if (data_phase_ && !IsProgram(c)) {
        if (!count_++) start_ = addr_;
        const uint8_t v = addr_ < data_.size() ? data_[addr_] : 0xff;
        addr_++;
        return v;
    }
    switch (c) {
    case 0x9f: return id_[idPos_++ % 3];
    case 0x05: return wel_ ? 2 : 0;              // never busy
    case 0xc8: return ear_;
    case 0x15: case 0x35: return fourByte_ ? 0x20 : 0;
    }
    if (!complained_ && complaints_ < 8) { complained_ = true; complaints_++; std::printf("[%s] flash: command %02x not modelled\n", tag_, c); }
    return 0xff;
}

} // namespace chips
