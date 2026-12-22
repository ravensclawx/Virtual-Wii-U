// See sound.h.
#include "debug/switches.h"
#include "gamepad/sound.h"
#include "gamepad/i2c.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamepad {

struct Sound::Impl {
    Services& soc;
    const I2c& i2c;              // for the codec's volume and mute registers

    uint32_t r[0x40] = {};
    uint32_t rp = 0;           /* hardware read pointer */
    double frac = 0;
    bool low_latched = false;

    /* host ring buffer (int16 stereo frames) */
#define HOST_FRAMES 16384
    int16_t host[HOST_FRAMES * 2] = {};
    unsigned host_w = 0, host_r = 0;
    FILE *wav = nullptr; uint32_t wav_bytes = 0;   /* pad.audio.wav: what is played, into a file */

    uint32_t QueuedBytes(void) {
        uint32_t start = r[0x08 / 4], end = r[0x0c / 4], wp = r[0x10 / 4];
        if (end <= start || wp < start || wp > end) return 0;
        uint32_t size = end - start;
        if (wp == end) return size;        /* loop mode (write pointer = ring end): plays the ring endlessly,
                                              as on the real pad (hb_pong, padnet, libpad audio) */
        return (wp + size - rp) % size;
    }

    uint32_t OutRead(uint32_t off, int size) {
        switch (off) {
        case 0x14: return rp;
        case 0x28: return QueuedBytes() / 8;
        case 0x30: return r[0x30 / 4];
        case 0x34: return (r[0x20 / 4] & 0x04) ? 0x04 : 0;           /* stop acknowledged */
        }
        return r[(off & 0xff) / 4];
    }

    void OutWrite(uint32_t off, uint32_t val, int size) {
        if (off == 0x30) { r[0x30 / 4] &= ~val; return; }            /* write-1-to-clear */
        if (off != 0x10 && off != 0x30 && val != r[(off & 0xff) / 4] && debug::Value("pad.audio.state")) fprintf(stderr, "[aout] +%02x <- %08x (was %08x) pc=%08x\n", off, val, r[(off & 0xff) / 4], soc.Pc());
        r[(off & 0xff) / 4] = val;
        if (off == 0x08) rp = val;                                     /* ring start resets the read pointer */
        if (off == 0x10) low_latched = false;
        if (off == 0x20 && !(val & 4) && (val & 1)) low_latched = false; /* (re)start */
    }

    /* TLV320AIC3012 DAC: page 0 reg 0x40 bit3/bit2 = left/right mute, regs 0x41/0x42 = left/right
     * digital volume (signed, 0.5 dB steps). The firmware programs these from the volume slider. */
    float DacGain(int reg, int mutebit) {
        static float tab[256]; static bool init;
        if (!init) { for (int i = 0; i < 256; i++) tab[i] = powf(10.0f, (int8_t)i * 0.5f / 20.0f); init = true; }
        if (i2c.CodecRegister(0, 0x40) & mutebit) return 0;
        return tab[i2c.CodecRegister(0, reg)];
    }
    static int16_t Saturate(float v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v; }
    void PushFrame(int16_t l, int16_t rr) {
        /* reg 0x40 bits 1:0: 01 = left volume follows right, 10 = right follows left */
        int follow = i2c.CodecRegister(0, 0x40) & 3;
        l  = Saturate(l  * DacGain(follow == 1 ? 0x42 : 0x41, 0x08));
        rr = Saturate(rr * DacGain(follow == 2 ? 0x41 : 0x42, 0x04));
        if (wav) { int16_t s[2] = { l, rr }; fwrite(s, 4, 1, wav); wav_bytes += 4; }
        unsigned w = host_w;
        if (((w + 1) % HOST_FRAMES) == host_r) return;                  /* host buffer full: drop */
        host[w * 2] = l; host[w * 2 + 1] = rr;
        host_w = (w + 1) % HOST_FRAMES;
    }

    int16_t prev[2] = { 0, 0 };
    void Tick(int cycles) {
        InTick(cycles);
        if (!(r[0] & 1)) return;
        /* control bit 22 selects 24 kHz (the driver's "rate 0"); otherwise 48 kHz. The firmware picks
           24 or 48 kHz sound-effect clips to match and copies them 1:1, so the rate sets the pitch. */
        bool half = r[0] & 0x400000;
        bool one = r[0x04 / 4] & 0x80;
        frac += cycles * ((half ? 24000.0 : 48000.0) / kClockHz);
        int n = (int)frac;
        frac -= n;
        uint32_t start = r[0x08 / 4], end = r[0x0c / 4];
        for (int i = 0; i < n; i++) {
            int16_t s[2] = { 0, 0 };
            /* +0x04 bit 7: the ring holds one channel, played on both sides. The firmware sets it (0x3e72) when the
               console's sound packets are marked as one channel, and then queues two bytes for each sample.
               ASSUMPTION: which of the bit's two states is which rests on that one case. */
            const uint32_t each = one ? 2 : 4;
            if (QueuedBytes() >= each) {
                uint8_t *p = soc.Memory(rp);
                if (p) memcpy(s, p, each);
                if (one) s[1] = s[0];
                rp += each;
                if (rp >= end) rp = start;
            }
            if (half)   /* host runs at 48 kHz: insert the midpoint */
                PushFrame((prev[0] + s[0]) / 2, (prev[1] + s[1]) / 2);
            PushFrame(s[0], s[1]);
            {   /* (debug) pad.audio.state: once a second, what the output block is playing */
                static int on = -1; static unsigned cnt, empty; static double sum; static int16_t last; static unsigned jumps;
                if (on < 0) on = debug::Value("pad.audio.state") != NULL;
                if (on) {
                    if (QueuedBytes() < each) empty++;
                    sum += (double)s[0] * s[0]; if (abs(s[0] - last) > 6000) jumps++; last = s[0];
                    if (++cnt >= (half ? 24000u : 48000u)) {
                        fprintf(stderr, "[aout] rate %d rms %.0f, queue empty %u frames, jumps %u, volume regs %02x %02x %02x\n", half ? 24000 : 48000, sqrt(sum / cnt), empty, jumps, i2c.CodecRegister(0, 0x40), i2c.CodecRegister(0, 0x41), i2c.CodecRegister(0, 0x42));
                        cnt = empty = jumps = 0; sum = 0;
                    }
                }
            }
            prev[0] = s[0]; prev[1] = s[1];
        }
        uint32_t thr = r[0x24 / 4] * 8;
        if (QueuedBytes() <= thr) {
            if (!low_latched) {
                low_latched = true;
                r[0x30 / 4] |= 0x08;
                if (r[0x2c / 4] & 0x08) soc.Raise(23);
            }
        } else low_latched = false;
    }

    /* the host side: the app's mixer takes the sound from the host ring */
    void Fill(int16_t *out, int frames) {
        for (int i = 0; i < frames; i++) {
            if (host_r != host_w) {
                out[i * 2] = host[host_r * 2];
                out[i * 2 + 1] = host[host_r * 2 + 1];
                host_r = (host_r + 1) % HOST_FRAMES;
            } else {
                out[i * 2] = out[i * 2 + 1] = 0;
            }
        }
    }
    /* frames waiting for the host device (used to drop/skip when the emulator runs ahead) */
    int Backlog(void) { return (int)((host_w + HOST_FRAMES - host_r) % HOST_FRAMES); }

    void WavClose(void) {
        if (!wav) return;
        uint32_t hdr[11] = { 0x46464952, 36 + wav_bytes, 0x45564157, 0x20746d66, 16, 0x00020001, 48000, 48000 * 4, 0x00100004, 0x61746164, wav_bytes };
        fseek(wav, 0, SEEK_SET); fwrite(hdr, 4, 11, wav); fclose(wav); wav = NULL;
    }

    /* ---- audio capture block (0xF0005480): microphone DMA + the ~180 Hz frame tick (IRQ 30)
     * that paces input polling and event dispatch in the firmware ---- */
    uint32_t ac[0x20] = {};
    double ac_frac = 0;
    uint32_t InRead(uint32_t off, int size) { return ac[(off & 0x7f) / 4]; }
    void InWrite(uint32_t off, uint32_t val, int size) {
        if (off == 0x48) { ac[0x40 / 4] &= ~val; return; }            /* 0x54C8: status clear */
        ac[(off & 0x7f) / 4] = val;
    }
    void InTick(int cycles) {
        ac_frac += cycles * (180.0 / kClockHz);
        if (ac_frac >= 1.0) { ac_frac -= 1.0; soc.Raise(30); }
    }

    ~Impl() { WavClose(); }

    Impl(Services& soc, const I2c& i2c) : soc(soc), i2c(i2c) {
        soc.Map(0xf0005400, 0x80, "aout", [this](uint32_t off, int size) { return OutRead(off, size); }, [this](uint32_t off, uint32_t val, int size) { OutWrite(off, val, size); });
        soc.Map(0xf0005480, 0x80, "acap", [this](uint32_t off, int size) { return InRead(off, size); }, [this](uint32_t off, uint32_t val, int size) { InWrite(off, val, size); });
        const char *w = debug::Value("pad.audio.wav");
        static bool gp_wav_begun;                    /* the recording goes on across restarts of the system chip */
        if (w && gp_wav_begun && (wav = fopen(w, "r+b"))) { fseek(wav, 0, SEEK_END); long n = ftell(wav); wav_bytes = n > 44 ? (uint32_t)(n - 44) : 0; }
        else if (w && (wav = fopen(w, "wb"))) { uint8_t z[44] = { 0 }; fwrite(z, 1, 44, wav); gp_wav_begun = true; }
    }
};

Sound::Sound(Services& soc, const I2c& i2c) : impl_(new Impl(soc, i2c)) {}
Sound::~Sound() = default;
void Sound::Tick(int cycles) { impl_->Tick(cycles); }
void Sound::Fill(int16_t* out, int frames) { impl_->Fill(out, frames); }
int Sound::Backlog() const { return impl_->Backlog(); }
uint32_t Sound::OutControl() const { return impl_->r[0x04 / 4]; }

} // namespace gamepad
