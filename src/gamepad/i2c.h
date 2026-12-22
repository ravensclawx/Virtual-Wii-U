#pragma once
// I2C controllers at 0xF0005800.
//   0xF0005800 +0x00 pending (bit per channel), +0x04 irq enable, +0x08 write-1-to-clear
//   Renesas-style channels 2,3,4 at 0xF0005800 + ch*0x400:
//     +0x00 ctrl, +0x04 data, +0x08 command (b0 STOP, b1 START, b2 ACK, b5 RX next byte),
//     +0x18 status (b0 stopped, b2 ACK received, b3 transmitter), +0x1c error, +0x20 bus state
//   Samsung-style channels 0,1 at 0xF0005900 + ch*0x400 (not modelled in detail yet).
// All transfers complete instantly; IRQ 15 signals the CPU.
//
// The screen driver chip at 0x39 (Renesas R69208) is modelled by its commands: display on and off, the
// backlight, the answer the firmware checks (i2c.cpp; pad.panel=panasonic gives the other panel the firmware
// knows, as a plain store that is always lit). The other chips are kept here as plain register stores that
// answer their identity (ASSUMPTIONS, PHILOSOPHY.md rule 6): the camera at 0x21 (OmniVision OV7740) and the sound codec at 0x18 (TI
// TLV320AIC3012, paged), whose volume and mute registers the sound output reads.
#include "gamepad/services.h"
#include <cstdint>
#include <memory>

namespace gamepad {

class I2c {
public:
    explicit I2c(Services& soc);
    ~I2c();

    // A register of the sound codec, as the firmware last wrote it.
    uint8_t CodecRegister(int page, int reg) const;
    // The screen's backlight as the driver chip has it: 0 (dark, or the display off) to 255.
    int ScreenLight() const;
    // Power-Saving Mode is on in the driver chip (the backlight follows the picture).
    bool ScreenSaving() const;
    uint8_t CameraRegister(int reg) const;   // the camera sensor's (OV7740, at 0x21)

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
