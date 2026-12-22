#include "debug/switches.h"
#include "console/latte/dsp_interface.h"
#include "console/memory.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace console {

static bool AudioTraceOn() {
    static const bool on = debug::Value("audio.trace") != nullptr;
    return on;
}

uint8_t* DspInterface::DmaPointer(uint32_t addr, uint32_t bytes) {
    // Wii DSP transfers carry only the low 29 address bits. The loader
    // passes cached MEM1 pointers and the mailbox also sets the high bit.
    if (bus_.CompatWindow()) addr &= 0x1FFFFFFFu;
    return bus_.GetPpcPhysPtr(addr, bytes);
}

DspInterface::DspInterface(Bus& bus) : bus_(bus) {
    dsp_.mem = [this](uint32_t addr, uint32_t len) -> uint8_t* { return DmaPointer(addr, len ? len : 1); };
    dsp_.audioOut = [this](int ch, uint32_t addr, uint32_t bytes) {
        // The DMA streams can have different buffer boundaries within one period.
        {
            uint8_t* block = ch == 1 ? tvBlock_.data() : padBlock_.data();
            const size_t size = ch == 1 ? tvBlock_.size() : padBlock_.size();
            auto& used = audioUsed_[ch];
            if (bytes <= size - used) {
                if (const auto* pcm = DmaPointer(addr, bytes))
                    std::memcpy(block + used, pcm, bytes);
                used += bytes;
            }
        }
        if (dsp_.trace) { // once a second: where each output is playing from and how loud it is
            static uint32_t calls[2] = {}, peak[2] = {};
            if (const uint8_t* p = DmaPointer(addr, bytes)) {
                for (uint32_t i = 0; i + 1 < bytes; i += 2) {
                    int v = int16_t((p[i] << 8) | p[i + 1]);
                    if (v < 0) v = -v;
                    if (uint32_t(v) > peak[ch]) peak[ch] = uint32_t(v);
                }
            } else peak[ch] = 0xFFFFFFFFu;
            if (++calls[ch] >= 333u) {
                std::printf("[AUD] output %d: playing from %08x, peak %d over the last second\n", ch, addr, int(peak[ch]));
                calls[ch] = 0; peak[ch] = 0;
            }
        }
    };
    dsp_.audioBlockDone = [this](int ch) {
        static const bool stats = debug::Value("audio.stats") != nullptr;
        if (stats) { // are interrupts being taken, and does the mixer keep up with the stream?
            static uint32_t blocks[2] = {}, stillPending[2] = {}, lastLists = 0;
            if (ch == 0 ? aidInt_ : aid2Int_) stillPending[ch]++;
            if (++blocks[ch] >= 1000u && ch == 1) {
                const uint32_t lists = dsp_.commandLists.load();
                static uint64_t lastBusy = 0, lastSteps = 0;
                const uint64_t busy = dsp_.busyNanos.load(), steps = dsp_.stepsRun.load();
                std::printf("[AUDIO] per 1000 TV blocks (3 s): %u mixer frames; DSP busy %llu ms for %llu k instructions; unacknowledged %u/%u\n",
                            lists - lastLists, (unsigned long long)((busy - lastBusy) / 1000000u), (unsigned long long)((steps - lastSteps) / 1000u), stillPending[0], stillPending[1]);
                lastBusy = busy; lastSteps = steps;
                lastLists = lists; blocks[0] = blocks[1] = 0; stillPending[0] = stillPending[1] = 0;
            }
        }
        if (ch == 0) aidInt_ = true; else aid2Int_ = true;
        UpdateIrq();
    };
    dsp_.trace = debug::Value("audio.trace") != nullptr;
}

// audio.tv.wav=FILE: the TV output as six channels of 16 bits at 48 kHz, in the order of the stream (two-channel
// sound in the first two, the rest silent). The header is brought up to date every few seconds and at the end.
static void WavHeader(FILE* f, uint32_t bytes) {
    const uint32_t hdr[11] = { 0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00060001, 48000, 48000 * 12, 0x0010000C, 0x61746164, bytes };
    std::fseek(f, 0, SEEK_SET); std::fwrite(hdr, 4, 11, f); std::fseek(f, 0, SEEK_END);
}
void DspInterface::TvWav() {
    static const char* const path = debug::Value("audio.tv.wav");
    if (!path) return;
    if (!tvWav_) {
        static bool begun = false;       // the recording goes on across the console's restarts
        tvWav_ = std::fopen(path, begun ? "r+b" : "wb");
        if (!tvWav_) return;
        if (begun) { std::fseek(tvWav_, 0, SEEK_END); const long n = std::ftell(tvWav_); tvWavBytes_ = n > 44 ? uint32_t(n - 44) : 0; }
        else { const uint8_t z[44] = {}; std::fwrite(z, 1, 44, tvWav_); begun = true; }
    }
    uint8_t out[144 * 12] = {};
    for (int i = 0; i < 144; i++)
        for (int c = 0; c < tvChannels_; c++) {   // big-endian to the file's little-endian
            const uint8_t* s = &tvBlock_[size_t(i * tvChannels_ + c) * 2];
            out[(i * 6 + c) * 2] = s[1]; out[(i * 6 + c) * 2 + 1] = s[0];
        }
    std::fwrite(out, 1, sizeof out, tvWav_);
    tvWavBytes_ += sizeof out;
    if (tvWavBytes_ % (sizeof out * 1000u) == 0) WavHeader(tvWav_, tvWavBytes_);
}
DspInterface::~DspInterface() {
    dsp_.SetHalted(true); // quiesce callbacks before their buffers are destroyed
    if (tvWav_) { WavHeader(tvWav_, tvWavBytes_); std::fclose(tvWav_); }
}

void DspInterface::Tick(uint32_t cycles) {
    dbgBlkTicks_ += cycles;
    // The DSP runs on its own host thread, but its clock is tied to emulated time: kDspStepsPerTick
    // instructions per timer tick (~180 MIPS). Software depends on the order of "DSP finished the
    // frame" and "output block finished" (the Menu swaps its two output buffers on the first), and on
    // the console that order follows from how long the mix takes. So:
    //  - if the DSP thread is behind where its clock says it should be, wait for it here;
    //  - if it finished early, its interrupt is delivered when its clock would have reached that point.
    constexpr uint64_t kDspStepsPerTick = 96;
    // How far the DSP thread may be behind its clock before this thread stops to wait for it. (The
    // waiting shows up as time in sched_yield, about 3% in the Wii U Menu, but it happens while guest
    // time is being skipped faster than the DSP can run, time this thread would otherwise sleep.)
    constexpr uint64_t kDspSlack = 8192;
    if (dspPaceOn_) {
        dspPaceTicks_ += cycles;
        if (dsp_.Busy()) {
            const uint64_t need = dspPaceTicks_ * kDspStepsPerTick;
            if (dsp_.stepsRun.load(std::memory_order_relaxed) - dspPaceBase_ + kDspSlack < need) {
                const auto w0 = std::chrono::steady_clock::now();
                const auto giveUp = w0 + std::chrono::milliseconds(3);
                while (dsp_.Busy() && dsp_.stepsRun.load(std::memory_order_relaxed) - dspPaceBase_ + kDspSlack < need &&
                       std::chrono::steady_clock::now() < giveUp) std::this_thread::yield();
                dbgWaitNs_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count());
                dbgWaits_++;
            }
        }
    }
    if (dsp_.TakeCpuIrq()) {
        int64_t due = 0;
        if (dspPaceOn_) due = int64_t((dsp_.irqSteps.load(std::memory_order_relaxed) - dspPaceBase_) / kDspStepsPerTick) - int64_t(dspPaceTicks_);
        dspIrqDelay_ = due > 0 ? (due < 20000 ? due : 20000) : 0;
        dspIrqHeld_ = true;
    }
    if (dspIrqHeld_) {
        if (dspIrqDelay_ <= int64_t(cycles)) { dspIrqHeld_ = false; dspInt_ = true; UpdateIrq(); dbgSumIrq_ += dbgBlkTicks_; }
        else dspIrqDelay_ -= int64_t(cycles);
    }
    if (dspPaceOn_ && !dspIrqHeld_ && !dsp_.Busy()) dspPaceOn_ = false;
    // 144 frames at 48 kHz span 5695 + 5/16 LT_TIMER ticks. Retain the
    // fractional phase so audio and the guest timebase stay synchronized.
    dspAudioAccum_ += cycles * 16u;
    while (dspAudioAccum_ >= 91125u) {
        dspAudioAccum_ -= 91125u;
        dbgBlkTicks_ = 0;
        if (++dbgN_ >= 1000u) {
            if (debug::Value("audio.stats")) std::printf("[AUDIO] timing per 144-frame block: command list sent at tick %llu, DSP done at tick %llu; waited for the DSP %llu times, %llu us each\n",
                (unsigned long long)(dbgSumBabe_ / 1000u), (unsigned long long)(dbgSumIrq_ / 1000u), (unsigned long long)dbgWaits_, (unsigned long long)(dbgWaits_ ? dbgWaitNs_ / dbgWaits_ / 1000u : 0));
            dbgN_ = dbgSumBabe_ = dbgSumIrq_ = dbgWaitNs_ = dbgWaits_ = 0;
        }
        {
            audioUsed_[0] = audioUsed_[1] = 0;
            padBlock_.fill(0); tvBlock_.fill(0);
        }
        tvChannels_ = tvSix_ && !bus_.CompatWindow() ? 6 : 2;
        dsp_.frameBytes[1] = uint32_t(tvChannels_) * 2u;
        // AI_CONTROL.DMAFR selects 96 or 144 stereo frames per 3 ms.
        // Consume the guest buffer at its own clock before host conversion.
        const bool convert = bus_.CompatWindow() && wiiRate32_;
        dsp_.AudioAdvance(convert ? 96 : 144);
        if (convert) ConvertWiiAudio();
        // The legacy AI interface has one stereo DMA stream. Route it
        // to the television even if the GamePad receiver is disabled.
        if (bus_.CompatWindow())
            std::copy(padBlock_.begin(), padBlock_.end(), tvBlock_.begin());
        // In Cafe mode output 1 is the TV, output 0 is the GamePad. Submit once per period after releasing the
        // DSP lock, with silence for inactive channels, and silence too while the title has both
        // outputs stopped (the console's outputs keep running then): the host's audio queue stays
        // primed, and a gap in it always means this emulator fell behind.
        TvWav();
        if (periodDone) periodDone(tvBlock_, tvChannels_, padBlock_);
    }
}

// Convert the Wii 32 kHz stream to the common 48 kHz output with a
// three-phase windowed sinc. Keep 24 input frames across DMA periods so
// the 12-frame filter delay is constant even at a buffer boundary.
void DspInterface::ConvertWiiAudio() {
    static const auto weights = [] {
        std::array<std::array<double, 25>, 3> taps{};
        constexpr double pi = 3.141592653589793;
        taps[0][12] = 1;
        for (int phase = 1; phase < 3; ++phase) {
            double sum = 0;
            for (int i = 0; i <= 24; ++i) {
                const double x = i - 12 - phase / 3.0;
                if (std::abs(x) >= 12) continue;
                const double window = 0.5 + 0.5 * std::cos(pi * x / 12);
                taps[phase][i] = window * std::sin(pi * x) / (pi * x);
                sum += taps[phase][i];
            }
            for (auto& tap : taps[phase]) tap /= sum;
        }
        return taps;
    }();
    std::array<uint8_t, (24 + 96) * 4> input;
    std::copy(wiiHistory_.begin(), wiiHistory_.end(), input.begin());
    std::copy_n(padBlock_.begin(), 96 * 4, input.begin() + wiiHistory_.size());
    std::copy_n(input.begin() + 96 * 4, wiiHistory_.size(), wiiHistory_.begin());
    for (int frame = 0; frame < 144; ++frame) {
        const auto& taps = weights[frame * 2 % 3];
        for (int ch = 0; ch < 2; ++ch) {
            double sample = 0;
            for (int i = 0; i <= 24; ++i) {
                const auto* p = input.data() + (frame * 2 / 3 + i) * 4 + ch * 2;
                sample += taps[i] * int16_t((p[0] << 8) | p[1]);
            }
            const auto v = uint16_t(std::clamp(std::lround(sample), -32768L, 32767L));
            padBlock_[frame * 4 + ch * 2] = uint8_t(v >> 8);
            padBlock_[frame * 4 + ch * 2 + 1] = uint8_t(v);
        }
    }
}

// Wii mode backs ARAM with MEM2. The address counters wrap at 64 MiB.
// Transfers complete synchronously, with a separate W1C interrupt latch.
void DspInterface::AramDma(uint32_t count) {
    aramCount_ = count & 0x80000000u;
    uint32_t remaining = count & 0x03FFFFE0u;
    if (!remaining) return;
    while (remaining) {
        const uint32_t chunk = std::min(remaining, std::min(0x04000000u - aramAddr_,
                                                          0x00800000u - (mainAddr_ & 0x007FFFFFu)));
        auto* main = bus_.GetPhysPtr(mainAddr_, chunk);
        auto* aram = bus_.GetPhysPtr(0x10000000u + aramAddr_, chunk);
        if (main && aram) {
            if (count & 0x80000000u) std::memcpy(main, aram, chunk);
            else std::memcpy(aram, main, chunk);
        }
        mainAddr_ = (mainAddr_ + chunk) & 0x03FFFFFFu;
        aramAddr_ = (aramAddr_ + chunk) & 0x03FFFFFFu;
        remaining -= chunk;
    }
    aramInt_ = true;
    UpdateIrq();
}

uint32_t DspInterface::Read32(uint32_t paddr) {
    switch (paddr) {
    case 0x0C005000:
    case 0x0C280000: // CPU -> DSP mailbox: bit 31 set while the DSP has not taken the mail yet
        return dsp_.Running() ? (dsp_.CpuMailPending() ? 0x80000000u : 0u) : 0u;
    case 0x0C005004: // DSP_DMBH/DMBL (Wii alias)
    case 0x0C280004: // DSP -> CPU mailbox; the boot ROM answers 8071FEED when no microcode is running
        if (dsp_.Running()) return dsp_.CpuPeekMail();
        return (!bus_.CompatWindow() || bootMail_) ? 0x8071FEEDu : 0x0071FEEDu;
    case 0x0C005020: return mainAddr_;
    case 0x0C005024: return aramAddr_;
    case 0x0C005028: return aramCount_;
    case 0x0C005034:
    case 0x0C280034: { auto it = regs_.find(paddr); return ((it != regs_.end() ? it->second : 0u) & 0xFFFF0000u) | dsp_.Hw(0xBD); }
    case 0x0C005038:
    case 0x0C280038: return uint32_t(dsp_.AudioBytesLeft(0)) << 16; // AID_DMA_BYTES_LEFT (GamePad, upper 16-bit reg at +0x38)
    case 0x0C280044: { auto it = regs_.find(paddr); return ((it != regs_.end() ? it->second : 0u) & 0xFFFF0000u) | dsp_.Hw(0xC8); }
    case 0x0C280048: return uint32_t(dsp_.AudioBytesLeft(1)) << 16; // AID2_DMA_BYTES_LEFT (TV, upper 16-bit reg at +0x48)
    case 0x0C005008: // DSP_CSR (Wii alias)
    case 0x0C280008:
        return dspCsr_ | (aramInt_ ? 0x20u : 0u) | (dspInt_ ? 0x80u : 0u) | (aidInt_ ? 0x08u : 0u) | (aid2Int_ ? 0x1000u : 0u);
    default: { auto it = regs_.find(paddr); return it != regs_.end() ? it->second : 0u; } // an output register as written
    }
}

void DspInterface::Write32(uint32_t paddr, uint32_t val) {
    switch (paddr) {
    case 0x0C005020: mainAddr_ = val & 0x03FFFFE0u; return;
    case 0x0C005024: aramAddr_ = val & 0x03FFFFE0u; return;
    case 0x0C005028: AramDma(val); return;
    case 0x0C005000: // DSP_CMBH/CMBL (Wii alias)
    case 0x0C280000: { // Latte DSP_CMBH/CMBL (written as two 16-bit writes: hi then lo)
        if (!dspMailHalf_) { dspMailHalf_ = true; dspMailHi_ = val & 0xFFFF0000u; return; }
        dspMailHalf_ = false;
        val = dspMailHi_ | (val & 0xFFFFu);
        if (dspMailLog_ && dspMailLog_--) std::printf("[DSP] mail from CPU %08x%s\n", val, dsp_.Running() ? "" : " (boot ROM)");
        if (dsp_.Running()) {
            if (!dspPaceOn_) { dspPaceOn_ = true; dspPaceBase_ = dsp_.stepsRun.load(std::memory_order_relaxed); dspPaceTicks_ = 0; }
            AudEvent("cpu mail to dsp, at tick", val, uint32_t(dbgBlkTicks_)); if ((val >> 16) == 0xBABEu) dbgSumBabe_ += dbgBlkTicks_; dsp_.CpuWriteMail(val); return; }
        // Boot ROM protocol: 80F3xxxx selects a parameter, the next mail is its value, 80F3D001 starts.
        if (dspRomSel_ == 0) {
            if ((val & 0xFFFF0000u) == 0x80F30000u) dspRomSel_ = val;
            return;
        }
        const uint32_t sel = dspRomSel_;
        dspRomSel_ = 0;
        switch (sel & 0xFFFFu) {
        case 0xA001: dspTask_[0] = val; break; // IRAM image, main-memory address
        case 0xC002: dspTask_[1] = val; break; // IRAM DSP address
        case 0xA002: dspTask_[2] = val; break; // IRAM length in bytes
        case 0xB001: dspTask_[3] = val; break; // DRAM image, main-memory address
        case 0xC001: dspTask_[4] = val; break; // DRAM DSP address
        case 0xB002: dspTask_[5] = val; break; // DRAM length in bytes
        case 0xD001: {
            const uint8_t* iram = (dspTask_[0] && dspTask_[2]) ? DmaPointer(dspTask_[0], dspTask_[2]) : nullptr;
            const uint8_t* dram = (dspTask_[3] && dspTask_[5]) ? DmaPointer(dspTask_[3], dspTask_[5]) : nullptr;
            if (AudioTraceOn()) std::printf("[AUD] DSP task start: iram %08x+%x dram %08x+%x pc=%04x\n", dspTask_[0], dspTask_[2], dspTask_[3], dspTask_[5], val);
            dspMailLog_ = 40;
            dsp_.StartTask(iram, dspTask_[2], dspTask_[1], dram, dspTask_[5], dspTask_[4], uint16_t(val), bus_.CompatWindow());
            std::memset(dspTask_, 0, sizeof(dspTask_));
            break;
        }
        default: break;
        }
        return;
    }
    // Audio output stream registers. These are the CPU's view of the same hardware the DSP programs through
    // FFBD/FFBF/FFBE/FFCA (the GamePad's output, the CPU's first set) and FFC8/FFD0/FFFA/FFEE (the TV's, the
    // CPU's second set), so an application that takes over from the system's output program finds the stream
    // already running. Which of the DSP's sets is which of the CPU's is from the six-channel setting: the
    // library that mixes on the PowerPC gives the CPU's second set the six-channel blocks, the one that mixes
    // on the DSP gives them to its FFC8 set (cpu/dsp/dsp.cpp, AudioAdvance).
    case 0x0C005030:
    case 0x0C280030: // GamePad: address, low 29 bits (top 3 bits of the register are kept flags)
        dsp_.Hw(0xBE) = uint16_t((val >> 16) & 0x1FFFu);
        dsp_.Hw(0xBF) = uint16_t(val & 0xFFE0u);
        regs_[paddr] = val;
        return;
    case 0x0C280050: // GamePad: address bits 31..29
        dsp_.Hw(0xCA) = uint16_t((val >> 16) & 7u);
        regs_[paddr] = val;
        return;
    case 0x0C005034:
    case 0x0C280034: // GamePad: bit 15 = running, bits 14..0 = length in 32-byte blocks (the high half is kept)
        dsp_.SetAudioControl(0, uint16_t(val));
        regs_[paddr] = val;
        return;
    case 0x0C280040: // TV: address
        AudEvent("cpu writes TV address, at tick", val, uint32_t(dbgBlkTicks_));
        dsp_.Hw(0xFA) = uint16_t((val >> 16) & 0x1FFFu);
        dsp_.Hw(0xD0) = uint16_t(val & 0xFFE0u);
        regs_[paddr] = val;
        return;
    case 0x0C280054:
        AudEvent("cpu writes TV address top", val);
        dsp_.Hw(0xEE) = uint16_t((val >> 16) & 7u);
        regs_[paddr] = val;
        return;
    case 0x0C280044:
        AudEvent("cpu writes TV length", val);
        dsp_.SetAudioControl(1, uint16_t(val));
        regs_[paddr] = val;
        return;
    case 0x0C005008: // DSP_CSR (Wii alias)
    case 0x0C280008: // Latte DSP_CSR: bit 0 reset, 1 interrupt the DSP, 2 halt, 3/4 AID int+mask, 7/8 DSP int+mask
        if (val & 0x20u) aramInt_ = false;
        if (val & 1u) bootMail_ = aramInt_ = false;
        else if ((dspCsr_ & 4u) && !(val & 4u) && !dsp_.Running()) bootMail_ = true;
        if (val & 0x80u) dspInt_ = false;
        if (val & 0x08u) aidInt_ = false;
        if (val & 0x1000u) { if (aid2Int_) AudEvent("cpu acknowledges TV block interrupt, at tick", val, uint32_t(dbgBlkTicks_)); aid2Int_ = false; }
        if (val & 0x02u) dsp_.RaiseExternalInterrupt();
        if (val & 0x01u) { dsp_.Reset(); dspRomSel_ = 0; dspMailHalf_ = false; dspInt_ = false; dspMailLog_ = 40; std::printf("[DSP] reset (control register <- %08x)\n", val); }
        dspCsr_ = val & ~0x000010ABu;
        dsp_.SetHalted((val & 0x04u) != 0);
        UpdateIrq();
        return;
    default: return;
    }
}

} // namespace console
