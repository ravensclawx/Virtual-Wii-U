// See lcd.h.
#include "debug/switches.h"
#include "gamepad/lcd.h"
#include "gamepad/video_decoder.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamepad {

struct Lcd::Impl {
    Services& soc;
    VideoDecoder& decoder;

    RegisterFile lcd_stub;
    uint32_t palette[256] = {};
    uint32_t pal_idx = 0;

    uint32_t Read(uint32_t off, int size) {
        switch (off) {
        case 0x100: return pal_idx;
        case 0x104: return palette[pal_idx & 0xff];
        }
        return lcd_stub.regs[off / 4];
    }
    void Write(uint32_t off, uint32_t val, int size) {
        switch (off) {
        case 0x100: pal_idx = val & 0xff; return;
        case 0x104: palette[pal_idx & 0xff] = val; pal_idx = (pal_idx + 1) & 0xff; return;
        }
        if (off == 0x74 && val != lcd_stub.regs[0x74 / 4]) {      /* pad.lcd.frames=FROM-TO (emulated ms): new frames shown then */
            static int on = -1; static double from, to; static unsigned n; static int told;
            if (on < 0) { on = debug::Value("pad.lcd.frames") && sscanf(debug::Value("pad.lcd.frames"), "%lf-%lf", &from, &to) == 2; }
            if (on) {
                double ms = soc.Now() / 108000.0;
                if (ms >= from && ms < to) n++;
                else if (ms >= to && !told) { told = 1; fprintf(stderr, "[frames] %u in %.0f ms: %.1f a second\n", n, to - from, n * 1000.0 / (to - from)); }
            }
        }
        if (off == 0xc8) ScanSet(val);
        if (off == 0x80 && val != lcd_stub.regs[0x80 / 4]) {      /* pad.lcd: the layer switches, and what the palette's top bytes hold */
            static int lg = -1; if (lg < 0) lg = debug::Value("pad.lcd") != NULL;
            if (lg) {
                unsigned n[4] = { 0 }, other = 0;
                for (int i = 0; i < 256; i++) { uint32_t t = palette[i] >> 24; if (t == 0) n[0]++; else if (t == 0xff) n[1]++; else if (t == 0x80) n[2]++; else other++; }
                fprintf(stderr, "[lcd] %.0f ms: +0x80 <- %x (was %x); palette top bytes: %u x 00, %u x ff, %u x 80, %u other; entry 0 = %08x\n", soc.Now() / 108000.0, val, lcd_stub.regs[0x80 / 4], n[0], n[1], n[2], other, palette[0]);
            }
        }
        lcd_stub.regs[off / 4] = val;
    }

    Impl(Services& soc, VideoDecoder& decoder) : soc(soc), decoder(decoder), lcd_stub(soc, "lcd", 0xf0009400, 0x400) {
        for (int i = 0; i <= 32; i++) lcd_stub.regs[0x200 / 4 + i] = (uint32_t)i * 8;   /* identity, as on the pad */
        lcd_stub.regs[0x284 / 4] = 7;
        soc.Map(0xf0009400, 0x400, "lcd", [this](uint32_t off, int size) { return Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { Write(off, val, size); });
    }

    /* gamma: 33 points (+0x200, 9 bits, output 0..256 per input step of 8), applied to the channels enabled
       in +0x284 (bit 0..2). The firmware leaves the identity curve 0, 8, .. 256 with all three enabled. */
    uint32_t Gamma(uint32_t c) {
        uint32_t *r = lcd_stub.regs.data(), en = r[0x284 / 4] & 7, o = c & 0xff000000;
        for (int ch = 0; ch < 3; ch++) {
            uint32_t v = c >> (16 - 8 * ch) & 0xff;
            if (en & (1u << ch)) {
                uint32_t a = r[0x200 / 4 + (v >> 3)] & 0x1ff, b = r[0x200 / 4 + (v >> 3) + 1] & 0x1ff;
                v = (a * (8 - (v & 7)) + b * (v & 7)) / 8; if (v > 255) v = 255;
            }
            o |= v << (16 - 8 * ch);
        }
        return o;
    }
    /* Render to ARGB8888 buffer of kWidth x kHeight. */
    void Render(uint32_t *out) {
        uint32_t *r = lcd_stub.regs.data();
        uint32_t w = r[0x64 / 4], h = r[0x6c / 4], stride = r[0x70 / 4], addr = r[0x74 / 4];
        /* +0x80 bit 2: the decoder's picture is on the screen (the video driver sets it at a start, 0x181b4, and
           clears it at a stop, 0x1a5c4). Bit 4: the menu layer is on. Seen from the running firmware: while it
           streams it writes 0x16 and then 0x06 (menu layer off); for its TV remote screen over the console's picture
           it keeps 0x16 and loads a palette whose top bytes are 0xff for most entries and other values for the rest;
           with no picture (0x12) the top bytes are 0 and the layer is plainly visible.
           ASSUMPTION: with both layers on, a palette entry's top byte is how opaque the menu layer is over the
           picture (0xff covers it); with the picture off the top byte does nothing. */
        const uint32_t *pic = (r[0x80 / 4] & 4) ? decoder.Shown() : NULL;
        if (pic && !(r[0x80 / 4] & 0x10)) { memcpy(out, pic, kWidth * kHeight * 4); return; }
        if (pic && w && h && w <= kWidth && h <= kHeight && (r[0xb0 / 4] & 3) != 3) {
            const uint32_t st = stride ? stride : w;
            for (uint32_t y = 0; y < kHeight; y++) {
                const uint8_t *row = y < h ? soc.Memory(addr + y * st) : NULL;
                for (uint32_t x = 0; x < kWidth; x++) {
                    uint32_t v = pic[y * kWidth + x];
                    if (row && x < w) {
                        uint32_t c = palette[row[x]], a = c >> 24;
                        if (r[0x284 / 4] & 7) c = Gamma(c);
                        if (a == 0xff) v = c | 0xff000000;
                        else if (a) {
                            uint32_t o = 0xff000000;
                            for (int sh = 0; sh < 24; sh += 8) o |= ((((c >> sh) & 0xff) * a + ((v >> sh) & 0xff) * (255 - a)) / 255) << sh;
                            v = o;
                        }
                    }
                    out[y * kWidth + x] = v;
                }
            }
            return;
        }
        if (pic) { memcpy(out, pic, kWidth * kHeight * 4); return; }
        /* Neither the picture nor the menu layer: the firmware writes 0x02 while it changes the palette at its
           start, and for the time its video driver is stopped and started again (the camera going on or off, a
           change of title), with the layer's memory still holding what it last drew.
           ASSUMPTION: the screen is black then. */
        if (!(r[0x80 / 4] & 0x10)) { for (uint32_t i = 0; i < kWidth * kHeight; i++) out[i] = 0xff000000; return; }
        if (!w || !h || w > kWidth || h > kHeight) { memset(out, 0, kWidth * kHeight * 4); return; }
        if (!stride) stride = w;
        for (uint32_t y = 0; y < kHeight; y++) {
            for (uint32_t x = 0; x < kWidth; x++) {
                uint32_t c = 0xff000000;
                if (y < h && x < w) {
                    if ((r[0xb0 / 4] & 3) == 3) {                 /* RGB565 (stride in pixels) */
                        uint8_t *p = soc.Memory(addr + (y * stride + x) * 2);
                        if (p) { uint32_t v = p[0] | p[1] << 8, R = v >> 11, G = v >> 5 & 63, B = v & 31;
                                 c = 0xff000000 | (R << 3 | R >> 2) << 16 | (G << 2 | G >> 4) << 8 | (B << 3 | B >> 2); }
                    } else {
                        uint8_t *p = soc.Memory(addr + y * stride + x);
                        if (p) c = palette[*p] | 0xff000000;
                    }
                }
                out[y * kWidth + x] = r[0x284 / 4] & 7 ? Gamma(c) : c;
            }
        }
    }

    /* The display's scan. What the firmware's video output driver does with it (LVC, drvvout):
         +0x00 bits 0-10: clocks in a line less one (0x417), bits 16-27: a length it changes every refresh between
               838 and 1046 around 944 to speed the scan up or slow it down (0x17d4a: bang-bang on the sign of the
               phase error), so the refresh stays in step with the console's pictures;
         +0x04 bits 0-10: lines in a frame (0x1fe);
         +0xC8: written with the line the scan should be at now, so that line 508 comes at a picture's time (0x18242);
         +0xF8: a line (0x1e6) on the refreshes that take a new picture, 0x7ff on the others (0x189c8): the decoder's
               newest picture goes on the screen when the scan reaches it (ASSUMPTION);
         +0xFC: the microsecond clock held once a frame; the driver compares it with picture times (0x17cac, 0x1811e).
       Interrupt lines: 22 (handler 0x179be, the driver's event bit 1) and 21 (handler 0x1a53e by the record at 0xb0560,
       event bit 0: the driver reads +0xFC on it), neither handler touching a register.
       ASSUMPTIONS, none of them readable from the firmware: the clock is held and both lines raised when the scan
       reaches line 508 (the line the firmware aims at a picture's time); the changing length is that of the frame's
       last line; and the dot clock is such that a frame with length 944 lasts 1/59.94 s, the period in the driver's
       table (0xb04f4: 16683 us). Before the firmware sets the scan up: 59.94 a second. */
    double scan_pos = 0; int scan_line = 0;
    bool refreshed = false;
    void ScanEvent(void) {
        refreshed = true;
        lcd_stub.regs[0xfc / 4] = soc.Microseconds();
        soc.Raise(22);
        soc.Raise(21);
    }
    void Tick(int cycles) {
        uint32_t *r = lcd_stub.regs.data();
        int h = (int)(r[0] & 0x7ff) + 1, v = (int)(r[1] & 0x7ff), trim = (int)((r[0] >> 16) & 0xfff);
        scan_pos += cycles;
        if (h < 2 || v < 4) {
            if (scan_pos >= 108000000.0 / 59.94) { scan_pos -= 108000000.0 / 59.94; ScanEvent(); }
            return;
        }
        if (!trim) trim = 944;
        const double per_clock = (108000000.0 / 59.94) / ((double)(v - 1) * h + 944 + 1);
        for (;;) {
            double len = (scan_line == v - 1 ? trim + 1 : h) * per_clock;
            if (scan_pos < len) break;
            scan_pos -= len;
            if (++scan_line >= v) scan_line = 0;
            if (scan_line == v - 2) ScanEvent();
            if (scan_line == (int)(r[0xf8 / 4] & 0x7ff)) decoder.Flip();
        }
    }
    void ScanSet(uint32_t line) { scan_line = (int)(line & 0x7ff); scan_pos = 0; }
};

Lcd::Lcd(Services& soc, VideoDecoder& decoder) : impl_(new Impl(soc, decoder)) {}
Lcd::~Lcd() = default;
void Lcd::Tick(int cycles) { impl_->Tick(cycles); }
bool Lcd::TakeRefresh() {
    const bool ready = impl_->refreshed;
    impl_->refreshed = false;
    return ready;
}
void Lcd::Render(uint32_t* out) { impl_->Render(out); }

} // namespace gamepad
