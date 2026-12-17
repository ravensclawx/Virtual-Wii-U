#pragma once
// A Wii Remote's loudspeaker: its ten registers (0xA20000 on), the on and mute reports and the sound data report.
// STAND-IN, from what is publicly known of the remote (its firmware is not among the dumps):
//   register 2      data format: 0x00 4-bit Yamaha ADPCM (high half of each byte first), 0x40 signed 8-bit samples
//   registers 3, 4  rate, low byte first: 6 MHz (ADPCM) or 12 MHz (8-bit) divided by the sample rate
//   register 5      volume, full at 0x40 for ADPCM and 0xFF for 8-bit
//   register 8      1 starts it
// ASSUMPTIONS: the ADPCM decoder starts afresh when the speaker is switched on or started; a format other than the two
// makes no sound; the sound is as the numbers say, not as a speaker of that size gives it. The remote's own
// buffer is not modelled: data that comes faster than it is played waits here.
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace remote {

class RemoteSpeaker {
public:
    void Enable(bool on);                                            // report 0x14
    void Mute(bool on) { muted_ = on; }                              // report 0x19
    bool Enabled() const { return enabled_; }
    void Write(uint32_t reg, uint8_t value);
    uint8_t Read(uint32_t reg) const { return reg < sizeof regs_ ? regs_[reg] : 0; }
    void Data(const uint8_t* p, size_t n);                           // report 0x18
    // What it plays, 48 kHz one channel: up to `max` samples made since last asked; returns how many. For the
    // host's audio thread; all else is called from the machine's.
    int Take(int16_t* out, int max);

private:
    void Sample(int v);
    void Reset() { predictor_ = 0; step_ = 127; last_ = 0; at_ = 0; }
    static constexpr uint32_t kRing = 16384;
    uint8_t regs_[10] = {};
    bool enabled_ = false, muted_ = false;
    int predictor_ = 0, step_ = 127;                                 // the ADPCM decoder's state
    int last_ = 0;                                                   // the sample before, for the change of rate
    double at_ = 0;                                                  // the next output sample's place between the two
    int16_t ring_[kRing];
    std::atomic<uint32_t> w_{0}, r_{0};
};

// The speaker of the Wii Remote in range.
RemoteSpeaker& TheSpeaker();

} // namespace remote
