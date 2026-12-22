#pragma once

#include <array>
#include <cstdint>
#include <cstdio>

namespace console {

// The TV pane is a fixed HDMI sink. Its EDID describes the modes the
// presenter can scale and its sound, independent of the monitor on which
// the user puts the emulator window. The sound is a setting: a television
// with two loudspeakers (two-channel PCM), or one with a surround system
// behind it (also six-channel PCM at 48 kHz, 16 bits, and the 5.1 speaker
// allocation). The EDID is made up either way.
constexpr std::array<uint8_t, 256> TvEdid(bool surround) {
    std::array<uint8_t, 256> e{
        0, 255, 255, 255, 255, 255, 255, 0,
        0x0c, 0x26, 1, 0, 0, 0, 0, 0, 1, 32, // CAF, week 1 of 2022
        1, 3, 0x80, 0, 0, 120, 0x0a,
        0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54,
        0x20, 0, 0,
        1,1, 1,1, 1,1, 1,1, 1,1, 1,1, 1,1, 1,1,
        // Preferred timing, 1280x720 at 60 Hz, 74.25 MHz.
        0x01,0x1d,0x00,0x72,0x51,0xd0,0x1e,0x20,0x6e,0x28,0x55,0x00,0,0,0,0,0,0x1e,
        0,0,0,0xfc,0,'C','a','f','e',' ','T','V',10,32,32,32,32,32,
        0,0,0,0x10,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        0,0,0,0x10,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        1, 0,
        // CTA extension: native 720p, 1080p/i, 480p; stereo LPCM;
        // HDMI vendor block with physical address 1.0.0.0.
        2, 3, 20, 0x40,
        0x45, 0x84, 16, 5, 2, 3,
        0x23, 0x09, 0x07, 0x01,
        0x65, 0x03, 0x0c, 0x00, 0x10, 0x00
    };
    if (surround) {
        // The same, with a second audio descriptor (LPCM, 6 channels, 48 kHz, 16 bits) and a speaker
        // allocation block (front left/right, LFE, front centre, rear left/right).
        const uint8_t blocks[] = { 0x45, 0x84, 16, 5, 2, 3,
                                   0x26, 0x09, 0x07, 0x01, 0x0d, 0x04, 0x01,
                                   0x83, 0x0f, 0x00, 0x00,
                                   0x65, 0x03, 0x0c, 0x00, 0x10, 0x00 };
        e[130] = uint8_t(4 + sizeof blocks);
        for (unsigned i = 0; i < sizeof blocks; ++i) e[132 + i] = blocks[i];
    }
    for (unsigned base : {0u, 128u})
        for (unsigned i = 0; i < 127; ++i) e[base + 127] -= e[base + i];
    return e;
}

// AVE-HD control and DDC register pages on Latte's PPC I2C bus.
// The transmitter reports completed operations through the GPIO interrupt.
// Only the fixed, connected sink and the setup/mode-change commands are modeled.
class HdmiTransmitter {
public:
    bool surround = false;   // the television takes six-channel PCM (a setting)
    bool trace = false;      // i2c.trace: what the driver writes

    uint8_t Read(uint8_t dev, uint8_t reg) const {
        if (dev == 0x38) {
            if (reg == 0x02) return 0x18;
            if (reg == 0x03) return 0x07;
            if (reg == 0x08) return 0x18; // hot plug and receiver sense
            return control_[reg];
        }
        if (dev == 0x3e) return edidBuffer_[reg];
        return 0;
    }

    // Return true on a new interrupt edge. 0x90 summarizes the status
    // banks, which the driver acknowledges individually by writing ones.
    bool Write(uint8_t dev, uint8_t reg, uint8_t value) {
        if (trace) std::printf("[HDMI] write %02x:%02x = %02x\n", dev, reg, value);
        if (dev == 0x38) {
            if (reg == 0x94 || reg == 0x96) {
                control_[reg] &= ~value;
                if (!(control_[reg] & control_[reg + 8])) control_[0x90] &= ~(1u << (reg - 0x90));
                return false;
            }
            control_[reg] = value;
            if (reg == 0x11 && (value & 0x80)) {
                // The driver arms bank 6 before requesting a video change.
                // The TV driver polls bits 4 and 2 after command 0x95
                // even with only 0x81 enabled for interrupts. Assume the
                // polled mode-change status latches with the interrupt.
                if (value == 0x95) control_[0x96] |= 0x14;
                return Complete(6, 0x81);
            }
        } else if (dev == 0x3d) {
            if (reg == 0x89 && value == 0x03) { // reset complete
                control_[0x90] = control_[0x94] = control_[0x96] = 0;
                return Complete(4, 0x80);
            }
            if (reg == 0x81) block_ = value >> 7;
            if (reg == 0x83 && (value & 0x80)) {
                // The two 128-byte DDC reads populate the window at 0x3e.
                if (value == 0x82) {
                    static constexpr auto stereo = TvEdid(false), six = TvEdid(true);
                    const auto& edid = surround ? six : stereo;
                    const unsigned start = 128u * block_;
                    for (unsigned i = start; i < start + 128; ++i) edidBuffer_[i] = edid[i];
                }
                return Complete(4, 0x80);
            }
        }
        return false;
    }

private:
    bool Complete(unsigned bank, uint8_t status) {
        const uint8_t pending = status & control_[0x98 + bank];
        if (!pending) return false;
        const bool edge = !control_[0x90];
        control_[0x90] |= 1u << bank;
        control_[0x90 + bank] |= pending;
        return edge;
    }

    uint8_t block_ = 0;
    std::array<uint8_t, 256> control_{};
    std::array<uint8_t, 256> edidBuffer_{};
};

} // namespace console
