// See sound_in.h.
#include "soc/sound_in.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace soc {

void SoundIn::Reset() {
    fifo_.clear();
    micMode_ = false;
    lastMic_ = 0;
    run_ = false; start_ = 0; units_ = 0; next_ = ~0ull;
    pos_ = since_ = events_ = 0;
    zeroRun_ = gaps_ = gapFrames_ = 0;
    primed_ = false; dry_ = dropped_ = 0;
    logReads_ = 0; logNext_ = 0;
    std::memset(kept_, 0, sizeof kept_);
}

uint64_t SoundIn::UnitCycles16() const {                     // 16 x the chip's clock periods in one 16-byte unit
    const uint32_t ctl = K(0x04);
    const uint32_t bytesPerSec = ((ctl & 0x1000u) ? 24000u : 48000u) * (((ctl & 0x2000u) || oneChannel) ? 2u : 4u);
    return uint64_t(108000000u) * 16u * 16u / bytesPerSec;
}

void SoundIn::Advance() {
    if (!run_) { next_ = ~0ull; return; }
    const uint32_t ctl = K(0x04);
    const bool mono = (ctl & 0x2000u) || oneChannel, half = ctl & 0x1000u;
    const uint32_t S = K(0x60), E = K(0x64), P = K(0x08);
    const uint64_t unit16 = UnitCycles16();
    const uint64_t due = (now_ - start_) * 16u / unit16;
    while (units_ < due) {
        if (E > S) {
            if (uint8_t* p = mem_.Pointer((S + pos_) << 4, 16)) {
                for (int i = 0; i < 16; i += 2) {
                    int16_t v = 0;
                    if (micMode_) {
                        // Microphone path (mono 48 kHz from host): prime once to absorb host audio jitter, and on
                        // any brief underrun smoothly decay instead of resetting primed_ (which caused 10 ms silence holes).
                        if (!primed_ && fifo_.size() >= 1440u) primed_ = true;
                        if (primed_) {
                            if (mono || !(i & 2)) {
                                if (!fifo_.empty()) {
                                    int32_t s = fifo_.front();
                                    fifo_.pop_front();
                                    if (half && !fifo_.empty()) {
                                        s = (s + int32_t(fifo_.front())) >> 1;
                                        fifo_.pop_front();
                                    }
                                    lastMic_ = int16_t(s);
                                } else {
                                    dry_++;
                                    lastMic_ = int16_t((int32_t(lastMic_) * 31) >> 5);
                                }
                            }
                            v = lastMic_;
                        }
                    } else {
                        if (!primed_ && fifo_.size() >= 2u * 480u) primed_ = true;
                        if (primed_ && fifo_.empty()) { primed_ = false; dry_++; }
                        if (primed_) {
                            v = fifo_.front();
                            if (mono) { fifo_.pop_front(); if (!fifo_.empty()) fifo_.pop_front(); }
                            else fifo_.pop_front();
                            if (half && (mono || (i & 2))) for (int k = 0; k < 2 && !fifo_.empty(); k++) fifo_.pop_front();
                        }
                    }
                    p[i] = uint8_t(v); p[i + 1] = uint8_t(uint16_t(v) >> 8);
                }
            }
            if (S + ++pos_ >= E) pos_ = 0;
        }
        units_++;
        if (P && ++since_ >= P) { since_ = 0; events_ |= 1u; if (!(K(0x84) & 1u)) irq_.Raise(line_); }
    }
    const uint64_t toIrq = P ? uint64_t(P - since_) : 1u;
    next_ = start_ + ((units_ + toIrq) * unit16 + 15u) / 16u;
}

void SoundIn::Push(const uint8_t* be16, int frames) {
    micMode_ = false;
    for (int i = 0; i < frames * 2; i++) fifo_.push_back(int16_t(uint16_t(be16[i * 2]) << 8 | be16[i * 2 + 1]));
    if (log) for (int i = 0; i < frames; i++) {   // silent stretches of 1 ms or more in what the console sends
        if (!be16[i * 4] && !be16[i * 4 + 1] && !be16[i * 4 + 2] && !be16[i * 4 + 3]) zeroRun_++;
        else { if (zeroRun_ >= 48u) { gaps_++; gapFrames_ += zeroRun_; } zeroRun_ = 0; }
    }
    // The console and this chip are stepped in turns, so the sound arrives in bursts: the model holds 10 ms
    // back before it starts (and again after running dry) and never lets more than 60 ms wait.
    while (fifo_.size() > 2u * 2880u) { fifo_.pop_front(); dropped_++; }
    if (log && now_ >= logNext_) {
        logNext_ = now_ + 5u * 108000000ull;
        std::printf("[DRH] audio in: %zu samples waiting, ran dry %u times, dropped %u samples; the console's sound had %u silent stretches (%u ms)\n",
                    fifo_.size(), dry_, dropped_, gaps_, gapFrames_ / 48u);
    }
}

// Phase-locked WSOLA overlap-add splice: when host mic produces faster than guest consumes (guest < 100%),
// smoothly drop one pitch-matched ~20-35 ms segment with a 10 ms Hann crossfade instead of hard-chopping
// samples every 10 ms (which created 100 Hz robotic buzzing).
void SoundIn::CompressMicFifo() {
    constexpr size_t kBase = 480;     // leave 10 ms untouched at the playback head
    constexpr size_t kWin = 480;      // 10 ms crossfade window
    constexpr size_t kMinSkip = 720;  // 15 ms minimum drop
    constexpr size_t kMaxSkip = 1680; // 35 ms maximum drop
    if (fifo_.size() < kBase + kMaxSkip + kWin) return;

    auto corr = [&](size_t skip) -> double {
        double dot = 0.0, e0 = 1.0, e1 = 1.0;
        for (size_t i = 0; i < kWin; i += 4) {
            const double a = double(fifo_[kBase + i]);
            const double b = double(fifo_[kBase + skip + i]);
            dot += a * b; e0 += a * a; e1 += b * b;
        }
        return dot / std::sqrt(e0 * e1);
    };

    size_t bestSkip = 1200;
    double bestScore = -2.0;
    for (size_t d = kMinSkip; d <= kMaxSkip; d += 8) {
        const double sc = corr(d);
        if (sc > bestScore) { bestScore = sc; bestSkip = d; }
    }
    const size_t lo = bestSkip > kMinSkip + 8 ? bestSkip - 8 : kMinSkip;
    const size_t hi = std::min(kMaxSkip, bestSkip + 8);
    for (size_t d = lo; d <= hi; d++) {
        const double sc = corr(d);
        if (sc > bestScore) { bestScore = sc; bestSkip = d; }
    }

    // Hann crossfade fifo_[kBase .. kBase+kWin) into fifo_[kBase+bestSkip .. kBase+bestSkip+kWin)
    for (size_t i = 0; i < kWin; i++) {
        const double w = 0.5 - 0.5 * std::cos(3.14159265358979323846 * double(i) / double(kWin));
        const double a = double(fifo_[kBase + i]);
        const double b = double(fifo_[kBase + bestSkip + i]);
        fifo_[kBase + i] = int16_t(std::clamp(a * (1.0 - w) + b * w, -32768.0, 32767.0));
    }
    fifo_.erase(fifo_.begin() + ptrdiff_t(kBase + kWin), fifo_.begin() + ptrdiff_t(kBase + kWin + bestSkip));
    dropped_ += uint32_t(bestSkip);
}

void SoundIn::PushOne(const int16_t* samples, int count) {
    if (!micMode_) { fifo_.clear(); micMode_ = true; primed_ = false; lastMic_ = 0; }
    for (int i = 0; i < count; i++) fifo_.push_back(samples[i]);
    while (fifo_.size() > 3840u) CompressMicFifo();
}

uint32_t SoundIn::Read(uint32_t o) {
    switch (o) {
    case 0x6C: {
        Advance();
        const uint32_t w = pos_;
        if (logReads_) { logReads_--; std::printf("[DRH] audio in: position read %x at %.4f s (driver's place %x, since %x)\n", w, now_ / 108e6, K(0x68), since_); }
        return w;
    }
    case 0x78: return 0;
    case 0x80: return events_;
    default: return K(o);
    }
}

void SoundIn::Write(uint32_t o, uint32_t w) {
    if (o == 0x88) { events_ &= ~w; return; }
    if (o == 0x04) {
        if (w & 0xA2000000u) { pos_ = 0; since_ = 0; }
        const bool run = w & 1u;
        if (log) { std::printf("[DRH] audio in: control <- %08x (was %08x) at %.3f s; ring %x-%x, period %x, pos %x, since %x, driver's place %x\n", w, K(0x04), now_ / 108e6, K(0x60), K(0x64), K(0x08), pos_, since_, K(0x68)); logReads_ = 12; }
        if (run && !run_) {
            start_ = now_; units_ = 0;
            const size_t keep = micMode_ ? 1440u : (2u * 480u);
            while (fifo_.size() > keep) fifo_.pop_front();
        }
        run_ = run;
    }
    kept_[o / 4] = w;
}

bool SoundIn::Kept(uint32_t o, uint32_t& word) const {
    if (o == 0x88) return false;
    word = K(o);
    return true;
}

bool SoundIn::Plain(uint32_t o, bool write, uint32_t) {
    return write ? (o != 0x88 && o != 0x04) : (o != 0x6C && o != 0x78 && o != 0x80);
}

} // namespace soc
