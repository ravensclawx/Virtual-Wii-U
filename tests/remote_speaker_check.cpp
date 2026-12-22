// The Wii Remote's loudspeaker: started as the console's library does it, fed 8-bit samples and Yamaha ADPCM
// (encoded here) in pieces of 20 bytes, and what comes out at 48 kHz compared with what went in.
#include "remote/speaker.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
void Start(remote::RemoteSpeaker& s, uint8_t format, uint16_t rate, uint8_t volume) {
    s.Enable(true); s.Mute(true);
    s.Write(9, 1); s.Write(1, 8);
    const uint8_t regs[7] = { 0, format, uint8_t(rate), uint8_t(rate >> 8), volume, 0, 0 };
    for (uint32_t i = 0; i < 7; i++) s.Write(1 + i, regs[i]);
    s.Write(8, 1); s.Mute(false);
}
std::vector<uint8_t> Encode(const std::vector<int>& in) { // the usual encoder for this format: the nearest step each time
    static const int scale[8] = { 230, 230, 230, 230, 307, 409, 512, 614 };
    int predictor = 0, step = 127;
    std::vector<uint8_t> out;
    for (size_t i = 0; i < in.size(); i++) {
        const int delta = in[i] - predictor;
        int n = std::min(7, std::abs(delta) * 4 / step);
        const int diff = step * (2 * n + 1) / 8;
        predictor = std::clamp(predictor + (delta < 0 ? -diff : diff), -32768, 32767);
        step = std::clamp(step * scale[n] >> 8, 127, 24576);
        if (delta < 0) n |= 8;
        if (i & 1) out.back() |= uint8_t(n); else out.push_back(uint8_t(n << 4));
    }
    return out;
}
// The level of what is left after taking the wanted sine away, against the sine's own.
double Error(const std::vector<int16_t>& got, double hz, double amplitude, double delay) {
    double e = 0, p = 0;
    for (size_t i = 2400; i < got.size(); i++) {
        const double w = amplitude * std::sin(2 * M_PI * hz * (double(i) / 48000.0 - delay));
        e += (got[i] - w) * (got[i] - w); p += w * w;
    }
    return std::sqrt(e / p);
}
}

int main() {
    int bad = 0;
    for (bool adpcm : { false, true }) {
        remote::RemoteSpeaker s;
        const uint16_t rate = adpcm ? 2000 : 4000;      // 3000 samples a second in both formats
        Start(s, adpcm ? 0x00 : 0x40, rate, adpcm ? 0x20 : 0xFF);
        std::vector<uint8_t> bytes;
        if (adpcm) {
            std::vector<int> in(6000);
            for (size_t i = 0; i < in.size(); i++) in[i] = int(16000 * std::sin(2 * M_PI * 100 * double(i) / 3000.0));
            bytes = Encode(in);
        } else {
            for (size_t i = 0; i < 3000; i++) bytes.push_back(uint8_t(int8_t(std::lround(100 * std::sin(2 * M_PI * 100 * double(i) / 3000.0)))));
        }
        std::vector<int16_t> got;
        for (size_t i = 0; i < bytes.size(); i += 20) {
            s.Data(&bytes[i], std::min<size_t>(20, bytes.size() - i));
            int16_t block[2048];
            for (int n; (n = s.Take(block, 2048)) > 0;) got.insert(got.end(), block, block + n);
        }
        const size_t want = adpcm ? 96000 : 48000;
        if (got.size() + 32 < want || got.size() > want + 32) { std::fprintf(stderr, "%s: %zu samples, expected about %zu\n", adpcm ? "ADPCM" : "8-bit", got.size(), want); bad++; continue; }
        // One sample of its own rate late (it draws a line from each sample to the next); the volume halves the ADPCM.
        const double e = Error(got, 100, adpcm ? 8000 : 25600, 1.0 / 3000.0);
        if (e > 0.05) { std::fprintf(stderr, "%s: off by %.1f %%\n", adpcm ? "ADPCM" : "8-bit", e * 100); bad++; }
    }
    remote::RemoteSpeaker off;                          // switched off: nothing
    const uint8_t some[20] = { 1, 2, 3 };
    off.Data(some, 20);
    int16_t block[64];
    if (off.Take(block, 64) != 0) { std::fprintf(stderr, "a speaker that is off plays\n"); bad++; }
    if (bad) return 1;
    std::printf("remote_speaker_check: both formats as expected\n");
    return 0;
}
