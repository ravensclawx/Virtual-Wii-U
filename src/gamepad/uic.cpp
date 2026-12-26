// See uic.h.
#include "debug/switches.h"
#include "gamepad/uic.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamepad {

struct Uic::Impl {
    Uic& self;
    Services& soc;
    UicKeep& keep;
    const std::string dir;       // the folder of the GamePad's dumps
    const uint8_t* flash;        // the flash chip's contents (for the version this chip must report)

    uint8_t cmd[256] = {}; int ncmd = 0;
    uint8_t resp[256] = {}; int nresp = 0, presp = 0;

    uint8_t seq = 0;
    uint8_t boot_state = 0x2f;
    uint8_t boot_param = 0;
    uint8_t lcd_mode = 0;          /* command 0x11: 0 the screen is on */

    /* Commands the firmware sends whose meaning is not known, or only in part. What is known is from the
       firmware's side alone (its sender functions at 0x1253a, 0x12dbc, 0x12f68, 0x1330a, 0x123a0, and who calls
       them); the UIC's own program is not run. They are listed in PHILOSOPHY.md.
       - 0x0c, then 0x66 bytes: 4, then 32 groups of 3, then 2. The firmware's handler of the console's commands
         copies them from one of those (0x36d54), and many of the firmware's own states send a block of their own;
         at start it is all zeros. NOT KNOWN what it sets. Kept here, and nothing is done with it.
       - 0x0a, answered with 6 bytes that the firmware hands to the console as they are (0x36cbe). NOT KNOWN what
         they are. ASSUMPTION: zeros.
       - 0x0f, answered with 2 bytes. The first is the mode the UIC is in, in the numbering of "01 <mode>": the
         firmware turns it into its own state number by the inverse of the table it uses for that command
         (0x30a5e against 0x30938). Answered with the mode the system chip was started in. The second byte is not
         read by that function. ASSUMPTION: 0.
       - 0x14, alone, no answer: sent by the same states of the firmware that send 0x0c. NOT KNOWN.
       - 0x17 0xff, no answer: sent before "01 <mode>" for modes 0 and 6, to a UIC whose version is in a certain
         range. NOT KNOWN.
       The last two are counted and otherwise ignored. */
    uint8_t block0c[0x66] = {};
    unsigned seen14 = 0, seen17 = 0;

    static void Put16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }

    /* ---- UIC config EEPROM (addresses 0x1000-0x17FF; firmware config lives at 0x1100-0x16FF) ---- */
#define EE_BASE 0x1000
#define EE_SIZE 0x800
    uint8_t eeprom[EE_SIZE] = {};
    /* Read from uic_eeprom.bin.overlay when there is one, else from the dump uic_eeprom.bin; written to the overlay
       only, so the dump stays as it was taken. */

    static uint16_t Crc16(const uint8_t *p, int n) {
        uint16_t c = 0xffff;
        for (int i = 0; i < n; i++) {
            c ^= p[i];
            for (int b = 0; b < 8; b++) c = (c & 1) ? (c >> 1) ^ 0x8408 : c >> 1;
        }
        return c;
    }
    /* write a checksummed config block (data + crc16 LE) and its backup copy at +0x80 */
    void EepromBlock(uint32_t addr, const uint8_t *data, int n) {
        uint8_t *p = &eeprom[addr - EE_BASE];
        memcpy(p, data, n);
        uint16_t c = Crc16(p, n);
        p[n] = uint8_t(c); p[n + 1] = uint8_t(c >> 8);
        memcpy(p + 0x80, p, n + 2);
    }
    void EepromSave(void) {
        FILE *f = fopen((dir + "/uic_eeprom.bin.overlay").c_str(), "wb");
        if (f) { fwrite(eeprom, 1, EE_SIZE, f); fclose(f); }
    }
    void RepairLanguageSlot(void) {
        uint8_t *p = &eeprom[0x1356 - EE_BASE];
        if (p[0] <= 1 || Crc16(p, 4) != (p[4] | p[5] << 8)) return;
        fprintf(stderr, "[uic] language slot %d in the EEPROM is not valid; using slot 0\n", p[0]);
        p[0] = 0;
        const uint16_t c = Crc16(p, 4);
        p[4] = uint8_t(c); p[5] = uint8_t(c >> 8);
    }
    /* The touch panel. STAND-IN: no panel is modelled; its raw reading for a finger at a place on the screen is
       taken to be the one the stored calibration maps back to that place, so the picture under the finger is
       what gets touched, also after a calibration in System Settings (which rewrites the record with command 02).

       The record, from the firmware: it reads 0x1100-0x16FF into memory once at start and takes its settings from
       there by a table of lengths and places (program 0xb293c: length 0x12 at 0x244 from 0x1100, so 0x1344), and
       its default for that place (program 0xb289a) is 20 20 834 460 195 3723 3877 278: eight 16-bit words, low
       byte first, then the checksum every record has. The words are two reference points on the screen (x y, x y)
       and the panel's readings at them (x y, x y); the default is the mapping x = (rx - 195) * 814 / 3682 + 20,
       y = (ry - 278) * -440 / 3445 + 460.
       The console's software goes by the same record: Touch-Screen Calibration in System Settings was run, and
       wrote there the four words of its two targets and the readings it took at them ("02 13 44 12 ..."), after
       which touches landed as before. The same 18 bytes are also at 0x1253 and 0x12D3 in the one dump seen,
       outside the firmware's table and left alone by that calibration: taken to be the factory's copies, not used.
       ASSUMPTION: a record whose checksum is wrong or whose points coincide is taken as absent, and the
       firmware's default is used. */
    void TouchRaw(int sx, int sy, uint16_t& rx, uint16_t& ry) const {
        int c[8] = { 20, 20, 834, 460, 195, 3723, 3877, 278 };
        const uint8_t *p = &eeprom[0x1344 - EE_BASE];
        if (Crc16(p, 16) == (p[16] | p[17] << 8)) {
            int v[8];
            for (int i = 0; i < 8; i++) v[i] = p[2 * i] | p[2 * i + 1] << 8;
            if (v[0] != v[2] && v[1] != v[3] && v[4] != v[6] && v[5] != v[7]) memcpy(c, v, sizeof c);
        }
        const double x = c[4] + double(sx - c[0]) * (c[6] - c[4]) / (c[2] - c[0]);
        const double y = c[5] + double(sy - c[1]) * (c[7] - c[5]) / (c[3] - c[1]);
        rx = uint16_t(x < 0 ? 0 : x > 4095 ? 4095 : x + 0.5);
        ry = uint16_t(y < 0 ? 0 : y > 4095 ? 4095 : y + 0.5);
    }
    /* The battery. STAND-IN: no battery or charger is modelled; the level is set by hand (UicInput). One number,
       0..6, is given in two places:
       - bits 6:4 of report byte 0x49. The firmware takes 1 there as the battery being empty (0x11be6, once per
         start): in a run it left the console's network and switched the GamePad off within a few seconds. The
         console's software reads the same bits: the HOME Menu drew four bars for 6, three for 5, two for 4, an
         icon without blue bars for 3, one that comes and goes for 2, and a battery with a plug for 0.
       - the answer to command 0x10, which the firmware asks for its own screens (0x61f04).
       ASSUMPTIONS: that the two are the same number; that 0 is what the UIC gives while the AC adapter is
       charging the battery (from the plug the HOME Menu draws for it), so that is what the adapter's bit makes
       of any level here. Report byte 5 is left at 0x60 as it was:
       it is known as a battery reading of some kind, and nothing here was seen to depend on it. */
    uint8_t BatteryLevel() const {
        if (self.input.power_status & 0x01) return 0;
        const uint8_t lv = self.input.battery_level;
        return lv < 1 ? 1 : lv > 6 ? 6 : lv;
    }
    uint32_t version = 0;
    /* The UIC must report the same version as the UMI_ image in flash, or the firmware reflashes it. */
    void FindVersion(void) {
        uint32_t idx = 0x100000;   /* partition index of bank 0 */
        for (int i = 0; i < 16; i++) {
            const uint8_t *e = flash + idx + i * 16;
            if (!memcmp(e + 8, "UMI_", 4)) { memcpy(&version, e + 12, 4); return; }
        }
    }
    Impl(Uic& uic, Services& soc, const std::string& dir, const uint8_t* flash, int bootMode, UicKeep& keep) : self(uic), soc(soc), keep(keep), dir(dir), flash(flash) {
        FindVersion();
        if (debug::Value("pad.uic.subparam")) keep.subParam[0] = uint8_t(strtol(debug::Value("pad.uic.subparam"), NULL, 0));
        boot_param = (uint8_t)bootMode;
        FILE *f = fopen((dir + "/uic_eeprom.bin.overlay").c_str(), "rb");
        if (!f) f = fopen((dir + "/uic_eeprom.bin").c_str(), "rb");
        if (f && fread(eeprom, 1, EE_SIZE, f) == EE_SIZE) { fclose(f); RepairLanguageSlot(); return; }
        if (f) fclose(f);
        memset(eeprom, 0xff, EE_SIZE);
        uint8_t board = 0x21;   /* main version 1, sub version 2 */
        uint8_t region = 0x01;  /* USA */
        EepromBlock(0x1200, &board, 1);
        EepromBlock(0x1203, &region, 1);
        EepromSave();
    }

    /* 128-byte input report (same layout the GamePad later forwards to the console) */
    void BuildReport(uint8_t *r) {
        memset(r, 0, 128);
        UicInput *in = &self.input;
        r[0] = seq++;
        r[2] = uint8_t(in->buttons >> 8);          /* buttons, big endian: A B X Y LEFT RIGHT UP DOWN | ZL ZR L R + - HOME SYNC */
        r[3] = in->buttons & 0xff;        /* (decoded by the key table at LVC 0xb195c) */
        r[4] = in->power_status;          /* bit0 AC, bit1 power button, ... */
        r[5] = 0x60;                      /* (see BatteryLevel) */
        Put16(r + 6, in->lx);
        Put16(r + 8, in->ly);
        Put16(r + 10, in->rx);
        Put16(r + 12, in->ry);
        r[14] = in->volume;
        /* Motion sensors: accelerometer x y z (16 bits each), then gyroscope x y z (24 bits each). STAND-IN: no
           sensor is modelled; the values are set by hand (rest: 0x1000 on Z, lying flat). The gyroscope's place was
           confirmed only by its effect in one title. */
        for (int i = 0; i < 3; i++) {
            Put16(r + 15 + 2 * i, (uint16_t)in->acc[i]);
            r[21 + 3 * i] = (uint8_t)in->gyro[i]; r[22 + 3 * i] = (uint8_t)(in->gyro[i] >> 8); r[23 + 3 * i] = (uint8_t)(in->gyro[i] >> 16);
        }
        /* touch: 10 samples of (x,y) with pressure/valid bits */
        uint16_t rawx = 0, rawy = 0;
        if (in->touch_down) TouchRaw(in->tx, in->ty, rawx, rawy);
        for (int i = 0; i < 10; i++) {
            uint16_t x = in->touch_down ? rawx | 0x8000 : 0;
            uint16_t y = in->touch_down ? rawy | 0x8000 : 0;
            /* Bits 12-14 of the first two samples carry a 12-bit pressure reading, 3 bits each, low part first
               (the console's GamePad library unpacks the report this way; with pressure 0 the Wii U Menu took
               no touch). The value 0x400 is a stand-in: no panel is modelled behind it. */
            if (in->touch_down && i < 2) {
                const unsigned pressure = 0x400;
                x |= ((pressure >> (i * 6)) & 7) << 12;
                y |= ((pressure >> (i * 6 + 3)) & 7) << 12;
            }
            Put16(r + 36 + i * 4, x);
            Put16(r + 38 + i * 4, y);
        }
        /* The screen's state, as the console's GamePad library reads it back (vpad.rpl's report parser): bit 14 of
           three touch words. The last sample's y: the screen is on. The fourth sample's x: off, and any button
           brings it back (the library then asks for it). The fifth sample's y: off until the TV button.
           The firmware tells the UIC which with command 0x11 (0, 1, 2) and does not touch these bytes itself.
           ASSUMPTION: that the UIC sets the bits from that command, and that its fourth value (3) sets none. */
        r[0x49] = uint8_t((r[0x49] & 0x8f) | BatteryLevel() << 4);
        if (lcd_mode == 0) r[0x4b] |= 0x40;
        if (lcd_mode == 1) r[0x31] |= 0x40;
        if (lcd_mode == 2) r[0x37] |= 0x40;
        r[80] = in->extra_buttons;
        /* debug: pad.uic.poke=byte:mask@start_ms-end_ms forces bits in the raw report */
        static int pb = -2, pm; static double ps, pe;
        if (pb == -2) { const char *e = debug::Value("pad.uic.poke"); pb = -1; if (e) sscanf(e, "%x:%x@%lf-%lf", &pb, &pm, &ps, &pe); }
        if (pb >= 0) { double ms = soc.Now() / 108000.0; if (ms >= ps && ms < pe) r[pb] |= pm; }
        r[127] = r[0] ^ 0xff;
    }

    void Command(void) {
        nresp = presp = 0;
        switch (cmd[0]) {
        case 0x7f: resp[nresp++] = boot_state; break;            /* boot/power state: normal */
        case 0x05: resp[nresp++] = boot_param; break;    /* boot reason / boot parameter */
        case 0x0b:                                          /* UIC firmware version (big endian) */
            resp[0] = uint8_t(version); resp[1] = uint8_t(version >> 8); resp[2] = uint8_t(version >> 16); resp[3] = uint8_t(version >> 24);
            nresp = 4; break;
        case 0x07: BuildReport(resp); nresp = 128; break;  /* HID input report */
        case 0x13: resp[nresp++] = 0x01; break;            /* ready */
        case 0x10: resp[nresp++] = BatteryLevel(); break;   /* the battery level, 0..6 */
        case 0x1a: memcpy(resp, keep.startData, sizeof keep.startData); nresp = sizeof keep.startData; break;
        case 0x1c: memcpy(resp, keep.subParam, 4); nresp = 4; break;
        case 0x03: break;                                   /* EEPROM read: handled once address+length arrive */
        case 0x0a: memset(resp, 0, 6); nresp = 6; break;    /* (see block0c) */
        case 0x0f: resp[0] = boot_param; resp[1] = 0; nresp = 2; break;
        default: break;
        }
    }

    void ChipSelect(bool active) {
        if (!active && ncmd >= 2 && cmd[0] == 0x01 && (cmd[1] == 0x04 || cmd[1] == 0x03) && !self.poweredOff) {
            /* 01 04: off. 01 03: off, with the Wi-Fi chip left listening for the console's wake packet (the
               firmware's WOWLSETTING application sends it after setting the chip's packet filter). */
            keep.standby = cmd[1] == 0x03;
            fprintf(stderr, "[uic] the GamePad is %s\n", keep.standby ? "in stand-by (POWER or the console wakes it)" : "off (POWER turns it on)");
            self.poweredOff = true;
        }
        if (!active && ncmd >= 2 && cmd[0] == 0x19) {       /* the start data to keep */
            memset(keep.startData, 0, sizeof keep.startData);
            memcpy(keep.startData, cmd + 1, size_t(ncmd - 1) < sizeof keep.startData ? size_t(ncmd - 1) : sizeof keep.startData);
        }
        if (!active && ncmd >= 2 && cmd[0] == 0x0c) {       /* (see block0c) */
            memset(block0c, 0, sizeof block0c);
            memcpy(block0c, cmd + 1, size_t(ncmd - 1) < sizeof block0c ? size_t(ncmd - 1) : sizeof block0c);
        }
        if (!active && ncmd >= 1 && cmd[0] == 0x14) seen14++;
        if (!active && ncmd >= 1 && cmd[0] == 0x17) seen17++;
        if (!active && ncmd >= 2 && cmd[0] == 0x11) lcd_mode = cmd[1];                   /* the screen's state: see the report */
        if (!active && ncmd >= 5 && cmd[0] == 0x1b) memcpy(keep.subParam, cmd + 1, 4);   /* the second start parameter */
        /* 01 <mode>: the SoC asks the UIC to restart it in another mode. The firmware's MC_STATE module
           (LVC 0x30932) maps its app ids back to raw UIC modes (inverse of the boot-mode table at
           0x30734) and sends 01 <raw mode>. Other modes than 3 and 4 restart the SoC: inferred from that mapping. */
        if (!active && ncmd >= 2 && cmd[0] == 0x01 && cmd[1] != 0x03 && cmd[1] != 0x04 && cmd[1] <= 14) {
            fprintf(stderr, "[uic] SoC restart requested into mode %d\n", cmd[1]);
            self.rebootRequest = cmd[1];
        }
        if (!active && ncmd >= 4 && cmd[0] == 0x02) {      /* EEPROM write: 02 AH AL LEN data... */
            uint32_t a = (cmd[1] << 8) | cmd[2]; int n = cmd[3];
            for (int i = 0; i < n && 4 + i < ncmd; i++) {
                uint32_t e = a + i - EE_BASE;
                if (e < EE_SIZE) eeprom[e] = cmd[4 + i];
            }
            EepromSave();
        }
        if (active) { ncmd = 0; nresp = presp = 0; }
        else if (ncmd && (debug::Value("pad.uic.all") || ((debug::Value("pad.debug") || debug::Value("pad.uic")) && cmd[0] != 0x07))) {
            static int quiet;
            if (quiet < 200) {
                quiet++;
                fprintf(stderr, "[uic] cmd:");
                for (int i = 0; i < ncmd && i < 32; i++) fprintf(stderr, " %02x", cmd[i]);
                fprintf(stderr, "  (pc %08x lr %08x; stack code ptrs:", soc.Pc(), soc.Lr());
                if (debug::Value("pad.uic.stack")) {   /* return addresses on the stack: who issued this command */
                    for (int i = 0; i < 48; i++) { uint32_t v = soc.Peek32(soc.Sp() + i * 4); if ((v & 1) && v > 0x10000 && v < 0xc0000) fprintf(stderr, " %08x", v); }
                }
                fprintf(stderr, ")\n");
            }
        }
    }

    uint8_t Transfer(uint8_t out, bool rx) {
        if (!rx) {
            if (ncmd < 256) cmd[ncmd++] = out;
            if (ncmd == 1) Command();
            if (cmd[0] == 0x03 && ncmd == 4) {               /* 03 AH AL LEN -> LEN bytes */
                uint32_t a = (cmd[1] << 8) | cmd[2]; int n = cmd[3] ? cmd[3] : 256;
                for (int i = 0; i < n; i++) {
                    uint32_t e = a + i - EE_BASE;
                    resp[i] = e < EE_SIZE ? eeprom[e] : 0xff;
                }
                nresp = n; presp = 0;
            }
            return 0xff;
        }
        if (presp < nresp) return resp[presp++];
        return 0x00;
    }
};

Uic::Uic(Services& soc, const std::string& dir, const uint8_t* flash, int bootMode, UicKeep& keep) : impl_(new Impl(*this, soc, dir, flash, bootMode, keep)) {}
Uic::~Uic() = default;
void Uic::Select(bool active) { impl_->ChipSelect(active); }
void Uic::Send(uint8_t byte) { impl_->Transfer(byte, false); }
uint8_t Uic::Receive() { return impl_->Transfer(0xff, true); }

} // namespace gamepad
