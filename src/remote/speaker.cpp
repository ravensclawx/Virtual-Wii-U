#include "remote/speaker.h"
#include <algorithm>
#include <cstdio>

namespace remote {

RemoteSpeaker& TheSpeaker() { static RemoteSpeaker s; return s; }

void RemoteSpeaker::Enable(bool on) {
    if (on && !enabled_) { Reset(); std::printf("[WIIMOTE] loudspeaker on\n"); }
    enabled_ = on;
}

void RemoteSpeaker::Write(uint32_t reg, uint8_t value) {
    if (reg >= sizeof regs_) return;
    regs_[reg] = value;
    if (reg == 8 && (value & 1)) {
        Reset();
        std::printf("[WIIMOTE] loudspeaker started: format %02x, rate %u, volume %u\n", regs_[2], unsigned(regs_[3] | regs_[4] << 8), regs_[5]);
    }
}

void RemoteSpeaker::Data(const uint8_t* p, size_t n) {
    const int rate = regs_[3] | regs_[4] << 8;
    if (!enabled_ || !(regs_[8] & 1) || !rate) return;
    if (regs_[2] == 0x40) {
        for (size_t i = 0; i < n; i++) Sample(int(int8_t(p[i])) * 256 * regs_[5] / 0xFF);
    } else if (regs_[2] == 0x00) {
        static constexpr int kScale[8] = { 230, 230, 230, 230, 307, 409, 512, 614 };
        for (size_t i = 0; i < n * 2; i++) {
            const int nibble = (i & 1) ? (p[i / 2] & 0xF) : (p[i / 2] >> 4);
            const int diff = step_ * (2 * (nibble & 7) + 1) / 8;
            predictor_ = std::clamp(predictor_ + ((nibble & 8) ? -diff : diff), -32768, 32767);
            step_ = std::clamp(step_ * kScale[nibble & 7] >> 8, 127, 24576);
            Sample(predictor_ * std::min<int>(regs_[5], 0x40) / 0x40);
        }
    }
}

void RemoteSpeaker::Sample(int v) {
    if (muted_) v = 0;
    // From its own rate to 48 kHz, in a straight line from sample to sample.
    const double hz = (regs_[2] == 0x40 ? 12000000.0 : 6000000.0) / (regs_[3] | regs_[4] << 8);
    const double step = hz / 48000.0;
    uint32_t w = w_.load(std::memory_order_relaxed);
    const uint32_t r = r_.load(std::memory_order_acquire);
    for (; at_ < 1.0; at_ += step) {
        if (w - r >= kRing) continue;      // full: the newest is lost
        ring_[w++ % kRing] = int16_t(std::clamp(int(last_ + (v - last_) * at_), -32768, 32767));
    }
    at_ -= 1.0;
    last_ = v;
    w_.store(w, std::memory_order_release);
}

int RemoteSpeaker::Take(int16_t* out, int max) {
    const uint32_t r = r_.load(std::memory_order_relaxed);
    const int n = std::min<int>(max, int(w_.load(std::memory_order_acquire) - r));
    for (int i = 0; i < n; i++) out[i] = ring_[(r + uint32_t(i)) % kRing];
    r_.store(r + uint32_t(std::max(n, 0)), std::memory_order_release);
    return std::max(n, 0);
}

} // namespace remote
