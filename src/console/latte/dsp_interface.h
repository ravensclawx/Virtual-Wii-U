#pragma once
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <unordered_map>
#include "cpu/dsp/dsp.h"

namespace console {

class Bus;

// Latte's side of the sound DSP: the two mailboxes and the control register through which the Espresso talks
// to it, the sound-output registers (the CPU's view of the two output streams the DSP also programs), and the
// output clock: one period of 144 frames at 48 kHz for both outputs. A frame is two channels of 16 bits; on the
// TV output it is six while the console has it set so (SetTvSixChannels). The DSP core itself is cpu/dsp.
//
// Registers, at 0x0C280000 with the older alias at 0x0C005000 (addresses are passed whole: the two bases keep
// separate copies of what was written):
//   +0x00 mail to the DSP (written as two halves)     +0x04 mail from the DSP
//   +0x08 control: bit 0 reset, 1 interrupt the DSP, 2 halt; interrupt status/mask pairs 3/4 (first output's
//         period), 7/8 (the DSP's own), 12/13 (second output's period)
//   +0x30, +0x34, +0x50 first output (the GamePad's): address, running + length, address top
//   +0x40, +0x44, +0x54 second output (the TV's): the same
//
// STAND-IN: the DSP's boot ROM is not among the dumps, and the mail exchange it would hold while no program
// runs is done here on the host: 80F3xxxx selects a parameter, the next mail is its value, 80F3D001 copies the
// program from main memory and starts it; the mail-out register reads 8071FEED meanwhile.
// The DSP's interrupt is paced to emulated time here (Tick): see the comment there.
class DspInterface {
public:
    explicit DspInterface(Bus& bus);

    uint32_t Read32(uint32_t paddr);
    void Write32(uint32_t paddr, uint32_t val);
    void SetAramCountHigh(uint16_t high) { aramCount_ = uint32_t(high & 0x83FFu) << 16; }
    // Reading the low half consumes the message.
    void ConsumeMail() { if (dsp_.Running()) dsp_.CpuReadMail(); else bootMail_ = false; }

    // Time moves on by `cycles` ticks of Latte's timer (1.8984375 MHz).
    void Tick(uint32_t cycles);
    void SetWiiDmaRate32(bool enabled) {
        if (enabled != wiiRate32_) wiiHistory_.fill(0);
        wiiRate32_ = enabled;
    }

    // The interrupt line to the Espresso cores: called whenever a status or mask bit changed; IrqLine is its level.
    std::function<void()> irqChanged;
    bool IrqLine() const {
        return (aramInt_ && (dspCsr_ & 0x40u)) || (dspInt_ && (dspCsr_ & 0x100u)) || (aidInt_ && (dspCsr_ & 0x10u)) || (aid2Int_ && (dspCsr_ & 0x2000u));
    }

    // The TV output carries six channels to a frame instead of two (Latte's register 0x0D006E00, see latte.cpp).
    void SetTvSixChannels(bool six) { tvSix_ = six; }

    // One output period is over: what each output played in it (silence where it was stopped). The TV output's
    // block holds 144 frames of `tvChannels` channels, 2 or 6; the GamePad's always two.
    //
    // The order of the TV output's channels in a frame: right, left; and with six: front right, front left,
    // centre, low frequencies, surround right, surround left. Worked out from System Settings' surround sample
    // (audio.tv.wav): it plays one sound in each of the frame's channels 1, 0, 5, 4 in turn and then one in all
    // six, of which channel 3 alone holds only low frequencies (about 70 Hz), so 3 is the low-frequency channel
    // and 2 the centre. The console tells the television (audio infoframe, allocation 0x0B) the HDMI order front
    // left, front right, low frequencies, centre, rear left, rear right: the frame is that order with the two
    // channels of each pair exchanged, which is also how the GameCube's and the Wii's sound output had its
    // pair (right first), and makes the sample go front left, front right, surround left, surround right.
    // ASSUMPTION: that the three pairs are alike, so that left and right are as said (the other reading, left
    // first with centre and low frequencies exchanged by the hardware, is not excluded by anything the console
    // writes); and that a two-channel frame is the same first pair, right first. Not listened to.
    using AudioBlock = std::array<uint8_t, 144 * 4>;  // 3 ms of stereo BE16
    using TvBlock = std::array<uint8_t, 144 * 12>;    // 3 ms of up to six channels of BE16
    std::function<void(const TvBlock& tv, int tvChannels, const AudioBlock& pad)> periodDone;

    ~DspInterface();

private:
    void UpdateIrq() { if (irqChanged) irqChanged(); }
    bool wiiRate32_ = false;
    std::array<uint8_t, 24 * 4> wiiHistory_{};
    void ConvertWiiAudio();
    void TvWav();               // audio.tv.wav: what the TV output played, into a file

    Bus& bus_;
    DspCore dsp_;
    std::unordered_map<uint32_t, uint32_t> regs_; // the output registers as written, by address
    uint32_t dspCsr_ = 0, dspRomSel_ = 0, dspTask_[6] = {};
    uint8_t* DmaPointer(uint32_t addr, uint32_t bytes);
    void AramDma(uint32_t count);
    uint32_t mainAddr_ = 0, aramAddr_ = 0, aramCount_ = 0;
    bool bootMail_ = false, aramInt_ = false;
    bool aid2Int_ = false; // second output's block-done interrupt: status bit 12, mask bit 13
    bool dspInt_ = false, aidInt_ = false, dspMailHalf_ = false;
    uint32_t dspMailHi_ = 0, dspAudioAccum_ = 0;
    bool dspPaceOn_ = false;
    uint64_t dbgBlkTicks_ = 0, dbgSumBabe_ = 0, dbgSumIrq_ = 0, dbgWaitNs_ = 0, dbgWaits_ = 0, dbgN_ = 0;
    uint64_t dspPaceBase_ = 0, dspPaceTicks_ = 0;
    int64_t dspIrqDelay_ = 0;
    bool dspIrqHeld_ = false;
    AudioBlock padBlock_{};
    TvBlock tvBlock_{};
    size_t audioUsed_[2]{};
    bool tvSix_ = false;
    int tvChannels_ = 2;        // the TV output's channels in the period being played
    FILE* tvWav_ = nullptr;
    uint32_t tvWavBytes_ = 0;
    uint32_t dspMailLog_ = 0;   // mails still to be logged after a DSP reset or program start
};

} // namespace console
