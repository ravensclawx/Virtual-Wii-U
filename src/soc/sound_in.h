#pragma once
// The chip family's sound input (in the DRH at 0xF0005440, where the console's GamePad sound comes in). What
// arrives is written to a ring in memory. Offsets are from the block's base; the DRH's addresses are given too.
// From the DRH firmware's driver (drvacapt, 0x298-0xc46):
//   0x04 (0xF0005444)  control: bit 0 runs it (0x86c, 0x8da); bit 13 one channel instead of two, bit 12 24 kHz
//                      instead of 48 (0x782); bits 25, 29 and 31 are set and cleared again before a start (0x80c).
//   0x08 (0xF0005448)  units between interrupts (0x832: 1664 bytes over a divisor, in 16-byte units).
//   0x60 (0xF00054A0)  the ring's start, 0x64 (0xF00054A4) its end, in 16-byte units (0x604-0x60a: 208 units).
//   0x68 (0xF00054A8)  written by the driver: the ring's start, then at each interrupt the place a period further on.
//   0x6C (0xF00054AC)  read at each interrupt: how far the input has written, in units from the ring's start (0x298
//                      adds the start to it); 0x78 (0xF00054B8) two 5-bit counts of a finer position (read as 0 here).
//   0x80 (0xF00054C0)  events, bit 0 a period is in (handler 0xb7c, line 24); written back to 0x88 (0xF00054C8) to
//                      clear; 0x84 (0xF00054C4) the mask (0x100 while running, 0x111 when stopped).
// ASSUMPTIONS: the samples in the ring are 16-bit little-endian, left then right (the firmware sends the
// ring's bytes on as they are); the position starts again at the ring's start when the bits at 0x80c are
// pulsed; the interrupt comes each time the count at 0x08 more units are in; with nothing coming from
// the console the input writes silence.
//
// Every other register of the block is only kept.
#include "soc/interrupt_controller.h"
#include "soc/memory.h"
#include <cstdint>
#include <deque>

namespace soc {

class SoundIn {
public:
    static constexpr uint32_t kSize = 0x90u;

    // `clock`: the chip's clock (108 MHz), in periods since reset. `line`: the period interrupt's line.
    SoundIn(const uint64_t& clock, Memory& memory, InterruptController& irq, int line) : now_(clock), mem_(memory), irq_(irq), line_(line) { Reset(); }
    void Reset();

    // `offset` is word-aligned, `value` the whole word.
    uint32_t Read(uint32_t offset);
    void Write(uint32_t offset, uint32_t value);
    bool Kept(uint32_t offset, uint32_t& word) const;             // see InterruptController::Kept
    static bool Plain(uint32_t offset, bool write, uint32_t value);

    // Sound arriving at the input: 48 kHz, 16-bit big-endian, left then right.
    void Push(const uint8_t* be16, int frames);
    void PushOne(const int16_t* samples, int count);   // one channel at 48 kHz (a microphone): the same on both sides
    // Writes what has come in by now to the ring and raises the line for each period that is in.
    void Advance();
    // The clock value at which the next period will be in (~0: not running). Set by Advance().
    uint64_t NextEvent() const { return next_; }
    bool Running() const { return run_; }

    // One channel in the ring whatever bit 13 says. In the GamePad this is bit 5 of the sound output's control
    // (0xF0005404), which its driver sets with the microphone's format (SetFormat, 0x27c4) while it halves the
    // period's bytes and leaves bit 13 clear. ASSUMPTION: that the bit means this; it rests on the firmware's
    // echo canceller, which takes each 768-byte period as 8 ms of one channel at 48 kHz.
    bool oneChannel = false;
    bool log = false;        // debug: prints the block's state at each start and stop, and its queue every 5 s

private:
    uint32_t K(uint32_t offset) const { return kept_[offset / 4]; }
    uint64_t UnitCycles16() const;

    const uint64_t& now_;
    Memory& mem_;
    InterruptController& irq_;
    const int line_;
    std::deque<int16_t> fifo_;                               // what the console has sent: left, right, at 48 kHz (or mono when micMode_)
    bool micMode_ = false;
    int16_t lastMic_ = 0;
    bool run_ = false; uint64_t start_ = 0, units_ = 0, next_ = ~0ull;
    uint32_t pos_ = 0, since_ = 0, events_ = 0;
    uint32_t zeroRun_ = 0, gaps_ = 0, gapFrames_ = 0;
    bool primed_ = false; uint32_t dry_ = 0, dropped_ = 0;   // the model's own queue: see Push
    int logReads_ = 0;
    uint64_t logNext_ = 0;
    uint32_t kept_[kSize / 4];

    void CompressMicFifo();
};

} // namespace soc
