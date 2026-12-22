// See i2c.h.
#include "debug/switches.h"
#include "gamepad/i2c.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamepad {

struct I2c::Impl {
    Services& soc;

    /* ---- generic I2C slave devices: an 8-bit register pointer + 256 registers ---- */
    typedef struct {
        uint8_t pages[64][256];  /* paged devices (TI codecs) use register 0 as page select */
        uint8_t ptr, page;
        bool ptr_set;
        bool paged;
    } I2cDev;
    I2cDev devs[128] = {};
#define REGS(a) (devs[a].pages[devs[a].paged ? (devs[a].page & 63) : 0])

    /* ---- the screen driver chip at 0x39 (Renesas R69208). It takes commands: one byte, then its parameters.
       From the firmware's panel driver (0xf000-0x10400) and from what it sends when the console's Controller
       Settings are changed:
         0x28 / 0x29  display off / on;
         0x0A         read: the firmware tests bit 2 of the first byte for "the display is on" (0xf820), and sends
                      its whole set-up again every time it reads it clear;
         0xB0 n       unlock (2) and lock (3) the commands below;
         0xBB a b c d the backlight: b is 0x15, 0x2D, 0x4D, 0x7A, 0xB7 for Screen Brightness 1 to 5;
         0xB8 a ...   bit 0 of a is on with Power-Saving Mode;
         0xBF         read: the chip's identity.
       ASSUMPTIONS: the other bits of the 0x0A answer (0x98, as in the MIPI command set); the display is off
       after power-on; b is the backlight's duty out of 255 (gamepad.cpp shows 0xB7, the brightest used, as full); what
       Power-Saving Mode does to the picture (the chip dims the backlight by the picture's content and lifts
       the pixels to make up for it; its rule is not known: see gamepad.cpp for the one used). */
    struct Panel { bool modelled = false, on = false, saving = false; uint8_t duty = 0, cmd = 0; int n = 0; } panel;
    void PanelWrite(uint8_t b, bool first) {
        if (first) {
            panel.cmd = b; panel.n = 0;
            if (b == 0x28) panel.on = false;
            if (b == 0x29) panel.on = true;
            return;
        }
        if (panel.cmd == 0xbb && panel.n == 1) panel.duty = b;
        if (panel.cmd == 0xb8 && panel.n == 0) panel.saving = b & 1;
        panel.n++;
    }

    void DeviceStart(int addr) { devs[addr].ptr_set = false; }
    void DeviceWrite(int addr, uint8_t b) {
        I2cDev *d = &devs[addr];
        if (addr == 0x39 && panel.modelled) {
            PanelWrite(b, !d->ptr_set);
            if (!d->ptr_set) { d->ptr = b; d->ptr_set = true; }
            return;
        }
        if (!d->ptr_set) { d->ptr = b; d->ptr_set = true; return; }
        if (d->paged && d->ptr == 0) d->page = b;
        REGS(addr)[d->ptr++] = b;
    }
    uint8_t DeviceRead(int addr) {
        I2cDev *d = &devs[addr];
        if (addr == 0x39 && panel.modelled && panel.cmd == 0x0a) return uint8_t(0x98 | (panel.on ? 4 : 0));
        return REGS(addr)[d->ptr++];
    }

    /* ---- controller ---- */
    typedef struct {
        uint32_t regs[0x40 / 4];
        int state;          /* 0 idle, 1 expect address, 2 tx, 3 rx */
        int addr;
        uint8_t log[64]; int nlog; bool rx;
    } Chan;
    Chan ch[5] = {};
    uint32_t pending = 0, enable = 0;

    void ChannelInterrupt(int c) {
        pending |= 1u << c;
        if (enable & (1u << c)) soc.Raise(15);
    }

    void LogFlush(int c) {
        Chan *h = &ch[c];
        static const bool i2c_log = debug::Value("pad.debug") != NULL || debug::Value("pad.i2c") != NULL;
        if (!i2c_log || h->addr < 0) return;
        fprintf(stderr, "[i2c%d] %s 0x%02x:", c, h->rx ? "read " : "write", h->addr);
        for (int i = 0; i < h->nlog; i++) fprintf(stderr, " %02x", h->log[i]);
        if (debug::Value("pad.i2c.pc")) {                                  /* who is talking: pc, lr, stack words */
            fprintf(stderr, "   pc %08x lr %08x sp:", soc.Pc(), soc.Lr());
            for (int i = 0; i < 24; i++) fprintf(stderr, " %08x", soc.Peek32(soc.Sp() + 4 * i));
        }
        fprintf(stderr, "\n");
        h->nlog = 0;
    }

    uint32_t Read(uint32_t off, int size) {
        if (off < 0x100) {
            switch (off) {
            case 0x00: return pending;
            case 0x04: return enable;
            }
            return 0;
        }
        int c = off >> 10;
        uint32_t r = off & 0x3ff;
        if (c > 4) return 0;
        if (c >= 2 && r < 0x40) return ch[c].regs[r / 4];
        if (c < 2 && r >= 0x100 && r < 0x140) return ch[c].regs[(r - 0x100) / 4];
        return 0;
    }

    void ChannelWrite(int c, uint32_t r, uint32_t val) {
        Chan *h = &ch[c];
        uint32_t *R = h->regs;
        switch (r) {
        case 0x04: /* data */
            if (h->state == 1) {
                if (h->nlog && h->addr >= 0) LogFlush(c);
                h->addr = (val >> 1) & 0x7f;
                h->rx = val & 1;
                if (!h->rx) DeviceStart(h->addr);
                h->state = h->rx ? 3 : 2;
                R[0x18 / 4] = 0x04 | (h->rx ? 0 : 0x08);   /* ACK, transmitter if writing */
                ChannelInterrupt(c);
            } else if (h->state == 2) {
                DeviceWrite(h->addr, uint8_t(val));
                if (h->nlog < 64) h->log[h->nlog++] = uint8_t(val);
                R[0x18 / 4] = 0x0c;
                ChannelInterrupt(c);
            }
            R[1] = val;
            return;
        case 0x08: {
            uint32_t v = val;
            if (v & 0x02) {          /* START / repeated start */
                h->state = 1;
                v &= ~0x02u;
            }
            if ((v & 0x20) && h->state == 3) {   /* receive next byte */
                uint8_t b = DeviceRead(h->addr);
                if (h->nlog < 64) h->log[h->nlog++] = b;
                R[1] = b;
                R[0x18 / 4] = 0x04;
                v &= ~0x20u;
                ChannelInterrupt(c);
            }
            if (v & 0x01) {          /* STOP */
                LogFlush(c);
                h->state = 0;
                v &= ~0x01u;
                R[0x18 / 4] = 0x01;
                ChannelInterrupt(c);
            }
            R[2] = v;
            return;
        }
        default:
            R[r / 4] = val;
        }
    }

    void Write(uint32_t off, uint32_t val, int size) {
        if (off < 0x100) {
            switch (off) {
            case 0x04: enable = val; if (pending & enable) soc.Raise(15); break;
            case 0x08: pending &= ~val; break;
            }
            return;
        }
        int c = off >> 10;
        uint32_t r = off & 0x3ff;
        if (c > 4) return;
        if (c >= 2 && r < 0x40) { ChannelWrite(c, r, val); return; }
        if (c < 2 && r >= 0x100 && r < 0x140) {
            static int warned;
            if (!warned++ && debug::Value("pad.debug")) fprintf(stderr, "[i2c] samsung-type channel %d accessed (+%03x <- %08x), not modelled\n", c, r, val);
            ch[c].regs[(r - 0x100) / 4] = val;
        }
    }

    explicit Impl(Services& soc) : soc(soc) {
        for (int i = 0; i < 5; i++) ch[i].addr = -1;
        /* 0x39: LCD panel driver IC (Renesas R69208 / JDI panel); device-code register 0xBF */
        static const uint8_t r69208_id[5] = { 0x01, 0x22, 0x92, 0x08, 0x00 };
        /* pad.panel=panasonic: the other panel (Panasonic MN838985) LVC knows, whose ID's first word is 2 (#38) */
        static const uint8_t mn838985_id[5] = { 0x02, 0x00, 0x00, 0x00, 0x00 };
        const char *panel = debug::Value("pad.panel");
        const bool other = panel && !strcmp(panel, "panasonic");
        memcpy(&devs[0x39].pages[0][0xbf], other ? mn838985_id : r69208_id, 5);
        this->panel.modelled = !other;        /* the other panel's commands are not modelled: it is always lit */
        /* 0x21: OmniVision OV7740 camera (SCCB): PID/VER, manufacturer ID */
        devs[0x21].pages[0][0x0a] = 0x77; devs[0x21].pages[0][0x0b] = 0x42;
        devs[0x21].pages[0][0x1c] = 0x7f; devs[0x21].pages[0][0x1d] = 0xa2;
        /* 0x18: TI TLV320AIC3012 audio codec, paged */
        devs[0x18].paged = true;
        devs[0x18].pages[1][0x30] = 0x80;
        soc.Map(0xf0005800, 0x1400, "i2c", [this](uint32_t off, int size) { return Read(off, size); }, [this](uint32_t off, uint32_t val, int size) { Write(off, val, size); });
    }

    /* codec state for the audio output path */
    uint8_t CodecRegister(int page, int reg) const { return devs[0x18].pages[page & 63][reg & 0xff]; }
};

I2c::I2c(Services& soc) : impl_(new Impl(soc)) {}
I2c::~I2c() = default;
bool I2c::ScreenSaving() const { return impl_->panel.modelled && impl_->panel.saving; }
int I2c::ScreenLight() const { const auto& p = impl_->panel; return !p.modelled ? 255 : p.on ? p.duty : 0; }
uint8_t I2c::CodecRegister(int page, int reg) const { return impl_->CodecRegister(page, reg); }
uint8_t I2c::CameraRegister(int reg) const { return impl_->devs[0x21].pages[0][reg & 0xff]; }

} // namespace gamepad
