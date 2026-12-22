#pragma once
// The sound blocks of the GamePad's system chip.
//
// Output (0xF0005400): a ring in memory that feeds the codec.
//   +0x00 control (bit 0 enable, bit 22: 24 kHz instead of 48 kHz)   +0x08 ring start    +0x0C ring end
//   +0x04 bit 7: one channel in the ring instead of two (ASSUMPTION, from one case in the firmware)
//   +0x10 write pointer (software)       +0x14 read pointer (hardware)
//   +0x24 low-water threshold (8-byte units)                 +0x28 queued data (8-byte units)
//   +0x2C interrupt control              +0x30 interrupt status (bit 3: below threshold)
// Samples are 16-bit signed little-endian. The codec's volume and mute registers (on I2C) are applied, and the
// frames go to the GamePad's loudspeaker at 48 kHz.
//
// Input (0xF0005480). STAND-IN (PHILOSOPHY.md rule 6): only its 180 Hz tick (interrupt line 30), which paces
// the firmware's input polling and event dispatch. The microphone's samples come through the block at 0xF0005440 (soc/sound_in.h).
#include "gamepad/services.h"
#include <cstdint>
#include <memory>

namespace gamepad {

class I2c;

class Sound {
public:
    Sound(Services& soc, const I2c& i2c);
    ~Sound();

    void Tick(int cycles);
    // The loudspeaker's side: how many frames (48 kHz, 16-bit stereo) wait, and taking them.
    int Backlog() const;
    void Fill(int16_t* out, int frames);
    // The output's control word (+0x04). Its bit 5 belongs to the sound input (see soc/sound_in.h).
    uint32_t OutControl() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gamepad
