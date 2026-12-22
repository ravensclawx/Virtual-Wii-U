// See wifi.h.
#include "debug/switches.h"
#include "gamepad/wifi.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

/* pad.wifi.debug: every register access; pad.wifi: only the commands, events and joins */
static bool LogAll() { static const bool on = debug::On("pad.wifi.debug"); return on; }
static bool LogSome() { static const bool on = LogAll() || debug::On("pad.wifi"); return on; }
#define WLOG(...) do { if (LogAll()) fprintf(stderr, __VA_ARGS__); } while (0)
#define WLOG2(...) do { if (LogSome()) fprintf(stderr, __VA_ARGS__); } while (0)

namespace gamepad {

struct Wifi::Impl final : Station::Chip, soc::SdioCard {
    Services& soc;
    Station station{ *this };

    /* ======================================================================= card (SDIO) */
#define RAM_BYTES 0x80000
    uint8_t cccr[0x400] = {};        /* CCCR + FBRs */
    uint8_t cis[0x4000] = {};        /* CIS space 0x1000..0x4FFF */
    uint8_t f1regs[0x40] = {};        /* 0x10000.. */
    uint32_t sbwindow = 0;
    std::vector<uint8_t> chipram = std::vector<uint8_t>(RAM_BYTES);   /* dongle RAM at backplane 0 */
    bool arm_running = false, f2_ready = false;
    uint16_t rca = 0x0001;

    /* backplane cores (Sonics Silicon Backplane, 4KB each from 0x18000000) */
    enum { C_CC, C_SDIO, C_ARM, C_RAM, C_D11, NCORES };
    static inline const uint16_t core_id[NCORES] = { 0x800, 0x829, 0x82a, 0x80e, 0x812 };
    static inline const uint8_t  core_rev[NCORES] = { 17, 4, 2, 4, 15 };
    uint32_t coreregs[NCORES][0x400] = {};

    /* SDIO core (sdpcmd) register offsets */
#define SD_INTSTATUS 0x20
#define SD_HOSTINTMASK 0x24
#define SD_INTMASK 0x28
#define SD_TOSBMB 0x40
#define SD_TOHOSTMB 0x44
#define SD_TOSBMBDATA 0x48
#define SD_TOHOSTMBDATA 0x4c
#define I_HMB_FC_STATE (1u << 4)
#define I_HMB_FC_CHANGE (1u << 5)
#define I_HMB_FRAME_IND (1u << 6)
#define I_HMB_HOST_INT (1u << 7)


    uint32_t CoreRead32(uint32_t a) {
        uint32_t v = CoreRead32Quiet(a);
        if (a >= RAM_BYTES) WLOG("[wifi] core read  %08x -> %08x\n", a, v);
        return v;
    }
    uint32_t CoreRead32Quiet(uint32_t a) {
        if (a < RAM_BYTES) return *(uint32_t *)(chipram.data() + (a & ~3u));
        if (a >= 0x18000000 && a < 0x18000000 + NCORES * 0x1000) {
            int c = (a - 0x18000000) >> 12;
            uint32_t off = a & 0xffc;
            switch (off) {
            case 0xffc: return (0x4243u << 16) | (core_id[c] << 4) | (core_rev[c] & 0xf) | ((core_rev[c] & 0x30) << 8);
            case 0xff8: return 0x70000000u | (c == C_CC ? 0 : 0);   /* sbidlow */
            case 0xf80: return (0x18000000 + c * 0x1000) | (11 << 3); /* sbadmatch0: 4KB */
            case 0xf9c: return 0;                                      /* sbtmstatehigh */
            case 0xf90: return 0;                                      /* sbimstate */
            }
            if (c == C_CC) {
                switch (off) {
                case 0x00: return 0x4319 | (1u << 16) | (0u << 20) | ((uint32_t)NCORES << 24);
                }
            }
            if (c == C_RAM && off == 0x00) {
                /* coreinfo: 4 banks of 128KB: nb << 4 | bsz (bank size = 1 << (bsz + 14)) */
                return (4 << 4) | 3;
            }
            return coreregs[c][off / 4];
        }
        WLOG("[wifi] bp read %08x\n", a);
        return 0;
    }

    uint32_t ram_written = 0;
    void CoreWrite32(uint32_t a, uint32_t v) {
        if (a < RAM_BYTES) { *(uint32_t *)(chipram.data() + (a & ~3u)) = v; ram_written += 4; return; }
        WLOG("[wifi] core write %08x <- %08x\n", a, v);
        if (a >= 0x18000000 && a < 0x18000000 + NCORES * 0x1000) {
            int c = (a - 0x18000000) >> 12;
            uint32_t off = a & 0xffc;
            if (c == C_SDIO && off == SD_INTSTATUS) { coreregs[c][off / 4] &= ~v; CardInterruptUpdate(); return; }
            coreregs[c][off / 4] = v;
            if (c == C_SDIO && (off == SD_HOSTINTMASK || off == SD_INTMASK)) CardInterruptUpdate();
            if (c == C_SDIO && off == SD_TOSBMB) WLOG("[wifi] tosbmailbox %08x\n", v);
            if (c == C_ARM && off == 0xf98) {
                bool run = (v & 0x30001) == 0x10000;   /* clock on, not in reset */
                if (run && !arm_running) {
                    WLOG("[wifi] dongle ARM released from reset\n");
                    arm_running = true;
                }
                if (!run) arm_running = false;
            }
            return;
        }
        WLOG("[wifi] bp write %08x <- %08x\n", a, v);
    }

    uint8_t CoreRead8(uint32_t a) { return uint8_t(CoreRead32(a & ~3u) >> ((a & 3) * 8)); }
    void CoreWrite8(uint32_t a, uint8_t v) {
        if (a < RAM_BYTES) { chipram[a] = v; ram_written++; return; }
        uint32_t w = CoreRead32(a & ~3u);
        int sh = (a & 3) * 8;
        w = (w & ~(0xffu << sh)) | ((uint32_t)v << sh);
        CoreWrite32(a & ~3u, w);
    }

    /* ---------------------------------------------------------------- dongle (fake firmware) */
#define MAXFRAMES 256
    struct Frame { uint8_t data[8192 + 64]; int len; };   /* (a control answer: up to WLC_IOCTL_MAXLEN) */
    std::vector<Frame> rxq = std::vector<Frame>(MAXFRAMES); int rxq_head = 0, rxq_n = 0;
    int cur_pos = -1;                 /* read position within rxq[rxq_head] */
    uint8_t tx_seq_dongle = 0;
    uint8_t host_maxseq = 0xff;
    uint8_t told_maxseq = 0xff;    /* the window's end as the firmware last heard it */

    void PostHostInterrupt(uint32_t bits) {
        coreregs[C_SDIO][SD_INTSTATUS / 4] |= bits;
        CardInterruptUpdate();
    }

    void ChipSend(int chan, const uint8_t *payload, int plen) {
        if (rxq_n >= MAXFRAMES) return;
        Frame *f = &rxq[(rxq_head + rxq_n) % MAXFRAMES];
        /* data frames carry 2 pad bytes after the 12-byte SDPCM header (data offset 14), like the pad's own
           transmissions, so the IP header ends up 32-bit aligned: the firmware's IP stack does word loads */
        int hdr = chan == 2 ? 14 : 12, len = hdr + plen;
        memset(f->data, 0, sizeof f->data);
        f->data[0] = uint8_t(len); f->data[1] = uint8_t(len >> 8);
        f->data[2] = uint8_t(~len); f->data[3] = uint8_t((~len) >> 8);
        f->data[4] = tx_seq_dongle++;
        f->data[5] = chan & 0x0f;
        f->data[6] = 0;              /* next length */
        f->data[7] = uint8_t(hdr);   /* data offset */
        f->data[8] = 0;              /* flow control */
        f->data[9] = host_maxseq;    /* tx credit: max sequence host may send */
        told_maxseq = host_maxseq;
        if (plen) memcpy(f->data + hdr, payload, plen);
        f->len = len;
        rxq_n++;
        PostHostInterrupt(I_HMB_FRAME_IND);
    }

    static inline const uint8_t mac[6] = { 0x00, 0x19, 0xfd, 0x12, 0x34, 0x56 };
    uint8_t wifi_bssid[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x10 };  /* console MAC, from the SSID we're asked to join */

    /* Broadcom event (SDPCM channel 1): BDC header + Ethernet (type 0x886c) + bcmeth_hdr + wl_event_msg,
     * all big endian. The firmware's handler (LVC 0x1d7cc) reads type/status/reason at +4/+8/+12. */
    static void Be16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
    static void Be32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
    void Event(uint32_t type, uint32_t status, uint32_t reason, uint16_t flags) { EventFull(type, status, reason, flags, NULL, 0); }
    void EventData(uint32_t type, const uint8_t *data, int dlen) { EventFull(type, 0, 0, 0, data, dlen); }
    void EventFull(uint32_t type, uint32_t status, uint32_t reason, uint16_t flags, const uint8_t *data, int dlen) {
        uint8_t f[4 + 14 + 10 + 48 + 64];
        if (dlen > 64) dlen = 64;
        memset(f, 0, sizeof f);
        f[0] = 0x20;                                   /* BDC version 2 */
        uint8_t *e = f + 4;
        memcpy(e, mac, 6); memcpy(e + 6, wifi_bssid, 6); Be16(e + 12, 0x886c);
        uint8_t *b = e + 14;
        Be16(b, 0x8001); Be16(b + 2, uint16_t(10 + 48 - 4 + dlen)); b[4] = 0; b[5] = 0x00; b[6] = 0x10; b[7] = 0x18; Be16(b + 8, 1);
        uint8_t *m = b + 10;
        Be16(m, 1); Be16(m + 2, flags); Be32(m + 4, type); Be32(m + 8, status); Be32(m + 12, reason);
        Be32(m + 16, 0); Be32(m + 20, dlen); memcpy(m + 24, wifi_bssid, 6); strcpy((char *)m + 30, "wl0");
        if (dlen) memcpy(m + 48, data, dlen);
        if (type != 82) WLOG2("[wifi] -> event %u status %u reason %u flags %u\n", type, status, reason, flags);
        ChipSend(1, f, 4 + 14 + 10 + 48 + dlen);
    }

    /* Ethernet frames to/from the firmware (SDPCM channel 2, BDC header) */
    /* room for frames from outside: the air leaves the rest waiting rather than lose them here */
    int Room() const override { return MAXFRAMES - rxq_n; }
    void FrameIn(const uint8_t *eth, int len) override {
        static uint8_t f[2048];
        if (len > (int)sizeof f - 4) return;
        f[0] = 0x20; f[1] = 0; f[2] = 0; f[3] = 0;
        memcpy(f + 4, eth, len);
        ChipSend(2, f, len + 4);
    }
    int wake_pending = 0;   /* ticks until the wake packet is reported as sent */
    int join_pending = 0;   /* ticks until we report a successful association */
    char join_ssid[33] = {}; int join_ssid_len = 0;
    uint8_t join_key[64] = {}; int join_key_len = 0;     /* what the firmware gave with WLC_SET_WSEC_PMK (268) */
    bool linked = false;

    /* Event 0x52 (82): periodic TSF report. The firmware's handler (LVC 0x1daf0) takes the u32 at data+8 (read
       byte by byte, lowest first, by 0xa7008) as the
       console time and syncs the pad's 1 MHz clock to it (0x1cd4e: drift trim 27/9973, hard set if >8 ms off);
       data+0x10/+0x14 are stored as a 64-bit pair (used for deltas only; we put the 64-bit TSF there). */
    /* The network's clock as the console's side sends it ('T'), in place of the beacons that carry
       it on a radio. Reported to the firmware at once. ASSUMPTION: when the real chip reports it is not known. */
    void AirTime(uint64_t t) { if (linked) SendClock(t); }
    /* The network is gone (the access point took it down). ASSUMPTION: the chip reports this as WLC_E_LINK with the
       link flag clear, as it does when beacons stop; what else a real chip sends then is not known. */
    void LinkLost() override { if (linked) { linked = false; Event(16, 0, 0, 0); } }
    /* Wake-on-wireless. The firmware gives the chip a wake packet for the console ("wowl_pkt") and waits for
       event 79, its WOWL_WAKE_IND (handler at LVC 0x1daaa: the address in the event is printed, a flag is set).
       ASSUMPTIONS: the packet goes to the access point last asked for; the event (below, where the packet is sent) says
       that the packet has gone out. */
    /* Listening while the system chip is off: the packet filter the firmware arms before it asks the UIC for
       stand-by (pkt_filter_add: number 0x80, six bytes at offset 15 to equal the console's address;
       pkt_filter_enable: that number, 1). ASSUMPTION: a wake packet from that address is what the filter lets
       through, and the chip then raises its wake line to the UIC. */
    bool wake_filter = false; uint8_t wake_from[6] = {};
    std::string wake_path;
    void SaveWake() const {
        if (wake_path.empty()) return;
        if (FILE* f = fopen(wake_path.c_str(), "wb")) {
            uint8_t b[7]; b[0] = wake_filter ? 1 : 0; memcpy(b + 1, wake_from, 6);
            fwrite(b, 1, sizeof b, f); fclose(f);
        }
    }
    void SendClock(uint64_t t) {
        uint8_t dd[0x18]; memset(dd, 0, sizeof dd);
        for (int i = 0; i < 4; i++) { dd[8 + i] = dd[0x14 + i] = (uint8_t)(t >> (8 * i)); dd[0x10 + i] = (uint8_t)(t >> (32 + 8 * i)); }
        EventData(82, dd, sizeof dd);
    }

    /* Scanning. WLC_SCAN takes a channel list (wl_scan_params +64); WLC_SCAN_RESULTS answers BCME_BUFTOOSHORT (-14)
       when the results do not fit the caller's buffer, as the radio does. */
    static inline const uint8_t ch5[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165 };
    int scan_nch = 0, scan_pending = 0;
    uint8_t scan_ch[64] = {};
    /* The one network the console's side has up, with the extra elements of its beacon after the
       128-byte header (their place and length at +116 and +120). The list's version is 108: the stock firmware's
       pairing scan takes 107 or 108 only (LVC 0x86be0). ASSUMPTION: channel 36, signal -40. */
    int ScanResults(uint8_t *od, uint32_t dlen) {
        Station::Network net; uint32_t o = 12, count = 0;
        if (station.Scan(net)) {
            uint32_t L = (128 + net.ie_len + 3) & ~3u;
            if (o + L > dlen) return -14;
            uint8_t *b = od + o; memset(b, 0, L);
            uint32_t ver = 108; memcpy(b, &ver, 4); memcpy(b + 4, &L, 4);
            memcpy(b + 8, net.bssid, 6);
            b[16] = net.wsec ? 0x11 : 0x01;                   /* ESS, privacy if secured */
            b[18] = (uint8_t)net.ssid_len; memcpy(b + 19, net.ssid, net.ssid_len);
            b[72] = 36; b[73] = 0x1b;
            int16_t rssi = -40; memcpy(b + 78, &rssi, 2);
            uint16_t io = 128; uint32_t il = net.ie_len; memcpy(b + 116, &io, 2); memcpy(b + 120, &il, 4);
            memcpy(b + 128, net.ie, net.ie_len);
            o += L; count++;
        }
        uint32_t ver = 108; memcpy(od, &o, 4); memcpy(od + 4, &ver, 4); memcpy(od + 8, &count, 4);
        return 0;
    }

    /* answer a CDC ioctl */
    /* What the firmware has set in the chip, so a later read gives it back. The stock firmware reads its settings back
       after pairing to store them (country, "ampdu", and commands 37, 31, 61, 63 for what it set with 38, 32, 62, 64:
       LVC 0x1bb40 compares the same fields), and stops with error 165-5192 if the country comes back empty.
       Named settings by name; numbered ones under the set command's number, read with the number below it. */
    struct Setting { char name[32]; int cmd; uint8_t v[64]; int n; };
    Setting settings[96] = {}; int nsettings = 0;
    Setting *FindSetting(const char *name, int cmd, bool make) {
        for (int i = 0; i < nsettings; i++)
            if (name ? !strcmp(settings[i].name, name) : (!settings[i].name[0] && settings[i].cmd == cmd)) return &settings[i];
        if (!make || nsettings >= 96) return NULL;
        Setting *t = &settings[nsettings++]; memset(t, 0, sizeof *t);
        if (name) snprintf(t->name, sizeof t->name, "%s", name); else t->cmd = cmd;
        return t;
    }

    void Control(const uint8_t *p, int len) {
        uint32_t cmd, dlen, flags;
        memcpy(&cmd, p, 4); memcpy(&dlen, p + 4, 4); memcpy(&flags, p + 8, 4);
        const uint8_t *data = p + 16;
        int avail = len - 16; if (avail < 0) avail = 0;
        bool set = flags & 2;
        static uint8_t out[16 + 8192];
        if (dlen > 8192) dlen = 8192;                     /* (the firmware's WLC_IOCTL_MAXLEN; the host sends only the
                                                             first ~1.5 KB of a get, as dhd does: its length is the room) */
        memset(out, 0, 16 + dlen);
        memcpy(out, p, 16);
        uint8_t *od = out + 16;
        if ((int)dlen <= avail) memcpy(od, data, dlen); else memcpy(od, data, avail);
        char name[64] = "";
        if (cmd == 262 || cmd == 263) { /* GET_VAR / SET_VAR: buffer starts with the name */
            int n = 0; while (n < 63 && n < avail && data[n]) { name[n] = data[n]; n++; } name[n] = 0;
        }
        WLOG2("[wifi] ioctl %s cmd %u len %u %s\n", set ? "SET" : "GET", cmd, dlen, name);
        if (debug::Value("pad.wifi") && (strstr(name, "wowl") || strstr(name, "pkt_filter") || !strcmp(name, "wsec_key"))) {
            fprintf(stderr, "[wifi]   %s:", name);
            for (int i = (int)strlen(name) + 1; i < avail && i < 300; i++) fprintf(stderr, " %02x", data[i]);
            fprintf(stderr, "\n");
        }
        if (!set) {
            memset(od, 0, dlen);
            switch (cmd) {
            case 0: { uint32_t m = 0x14e46c77; memcpy(od, &m, 4); break; }      /* WLC_GET_MAGIC */
            case 1: { uint32_t v = 1; memcpy(od, &v, 4); break; }               /* WLC_GET_VERSION */
            case 51: { int st = ScanResults(od, dlen); if (st) { memcpy(out + 12, &st, 4); ChipSend(0, out, 16 + dlen); return; } break; }
            case 217: {                                       /* WLC_GET_VALID_CHANNELS: {count, channels} */
                uint32_t n = sizeof ch5; if (dlen < 4 + 4 * n) break;
                memcpy(od, &n, 4); for (uint32_t i = 0; i < n; i++) { uint32_t c = ch5[i]; memcpy(od + 4 + 4 * i, &c, 4); }
                break;
            }
            default: {                                        /* a numbered setting: what was set with the next number */
                Setting *t = FindSetting(NULL, (int)cmd + 1, false);
                if (t) memcpy(od, t->v, (uint32_t)t->n < dlen ? (uint32_t)t->n : dlen);
                break;
            }
            case 262:
                if (FindSetting(name, 0, false) && strcmp(name, "cur_etheraddr") && strcmp(name, "iscanresults")) {
                    Setting *t = FindSetting(name, 0, false);
                    memcpy(od, t->v, (uint32_t)t->n < dlen ? (uint32_t)t->n : dlen);
                }
                else if (!strcmp(name, "cur_etheraddr")) memcpy(od, mac, 6);
                else if (!strcmp(name, "ver")) strcpy((char *)od, "wl0: emulated 4.219.233.0");
                /* "iscanresults" (the firmware's pairing scan asks this way and prints status, buflen and count from
                   it): a status word, then the same list as WLC_SCAN_RESULTS. ASSUMPTION: status 0 = complete. */
                else if (!strcmp(name, "iscanresults") && dlen >= 16) { memset(od, 0, 4); ScanResults(od + 4, dlen - 4); }
                break;
            }
        }
        if (set && cmd == 263 && name[0]) {
            int at = (int)strlen(name) + 1; Setting *t = FindSetting(name, 0, true);
            if (t && avail > at) { t->n = avail - at > 64 ? 64 : avail - at; memcpy(t->v, data + at, t->n); }
        } else if (set && cmd != 263 && cmd != 50 && cmd != 26 && cmd != 268) {
            Setting *t = FindSetting(NULL, (int)cmd, true);
            if (t) { t->n = avail > 64 ? 64 : avail; memcpy(t->v, data, t->n); }
        }
        /* A wake packet for the console. Afterwards the chip reports event 79, the firmware's WOWL_WAKE_IND, which
           the firmware waits for before it restarts (it gives up after a while without it).
           ASSUMPTION: the event says that the packet has gone out, whoever heard it, and comes 100 ms after
           the setting: the console's host chip firmware waits for its chip's event without end, and a console
           starts with no GamePad about, so there it cannot be the other device's answer. */
        if (set && !strcmp(name, "wowl_pkt")) wake_pending = 2000;
        if (set && !strcmp(name, "wowl_pkt")) station.Wake(mac, wifi_bssid, data + 9, avail > 9 ? (avail - 9 > 512 ? 512 : avail - 9) : 0);
        if (set && !strcmp(name, "pkt_filter_add") && avail >= 15 + 32) { memcpy(wake_from, data + 15 + 20 + 6, 6); SaveWake(); }
        if (set && !strcmp(name, "pkt_filter_enable") && avail >= 18 + 8) { wake_filter = data[18 + 4] != 0; SaveWake(); }
        if (set && cmd == 50 && avail >= 68) {           /* WLC_SCAN: the channels asked for (none: all) */
            uint32_t cn; memcpy(&cn, data + 64, 4); cn &= 0xffff;
            scan_nch = 0;
            for (uint32_t k = 0; k < cn && k < sizeof scan_ch && 68 + 2 * (int)k + 1 < avail; k++) scan_ch[scan_nch++] = data[68 + 2 * k];
            scan_pending = 20000;
        }
        /* WLC_DISASSOC: the firmware leaves the network (before it sets the chip up for stand-by, and elsewhere).
           The chip is then no station of that network, so the network going down later is nothing to it.
           ASSUMPTION: the chip reports no event of its own for a leave it was told to make (the firmware goes on
           at once, with its own "DRVEVT_EVENT_WIFI_DISCONNECT"). */
        if (set && cmd == 52 && linked) { linked = false; station.Leave(); }
        if (set && cmd == 268 && avail >= 4) {          /* the key: length(2), flags(2), key */
            join_key_len = data[0] | data[1] << 8; if (join_key_len > 64) join_key_len = 64;
            if (join_key_len > avail - 4) join_key_len = avail - 4;
            memcpy(join_key, data + 4, join_key_len);
        }
        if (set && cmd == 134 && avail >= 4) { uint32_t w; memcpy(&w, data, 4); if (!w) join_key_len = 0; }   /* no security: no key */
        if (set && cmd == 26 && avail >= 36) {         /* WLC_SET_SSID: join. SSID "WiiU" + console MAC in hex */
            uint32_t sl; memcpy(&sl, data, 4);
            char ssid[33] = ""; if (sl > 32) sl = 32; memcpy(ssid, data + 4, sl); ssid[sl] = 0;
            WLOG2("[wifi] join '%s'\n", ssid);
            memcpy(join_ssid, ssid, sl); join_ssid[sl] = 0; join_ssid_len = (int)sl;
            if (sl == 16 && !strncmp(ssid, "WiiU", 4))
                for (int i = 0; i < 6; i++) { unsigned v; sscanf(ssid + 4 + i * 2, "%2x", &v); wifi_bssid[i] = v; }
            join_pending = 2000;
        }
        memset(out + 8, 0, 0); /* flags preserved (contains request id) */
        uint32_t status = 0; memcpy(out + 12, &status, 4);
        ChipSend(0, out, 16 + dlen);
    }

    /* host -> dongle frame on F2 */
    uint8_t txbuf[8192] = {}; int txlen = 0;
    void FrameFromHost(const uint8_t *f, int n) {
        if (n < 12) return;
        int len = f[0] | (f[1] << 8);
        int chan = f[5] & 0x0f, doff = f[7];
        if (len > n) len = n;
        host_maxseq = uint8_t(f[4] + 8);
        if (chan == 0 && len - doff >= 16) Control(f + doff, len - doff);
        else if (chan == 2 && len - doff > 4) {              /* data: BDC header (4 + 4*dataOffset) + Ethernet */
            if (debug::Value("pad.wifi.tx.hdr")) {                     /* raw SDPCM + BDC header bytes of each data frame */
                static int hn; if (hn++ < 12) { fprintf(stderr, "[wifi] tx hdr len %d:", len); for (int i = 0; i < doff + 8 && i < len; i++) fprintf(stderr, " %02x", f[i]); fprintf(stderr, " | eth type %02x%02x\n", f[doff + 4 + 4 * f[doff + 3] + 12], f[doff + 4 + 4 * f[doff + 3] + 13]); }
            }
            const uint8_t *b = f + doff; int bl = 4 + b[3] * 4;
            { static int shown; if (shown++ < 3) WLOG("[wifi] pad data frame: doff %d bdc %02x %02x %02x %02x\n", doff, b[0], b[1], b[2], b[3]); }
            if (len - doff > bl) { station.Send(b + bl, len - doff - bl); }
            if (debug::Value("pad.wifi.tx.stack")) {                    /* who sent this frame: code pointers on the stack */
                static int shown2;
                if (shown2++ < 40) {
                    const uint8_t *e = b + bl;
                    fprintf(stderr, "[wifi] tx frame type %02x%02x len %d  pc %08x lr %08x stack:", e[12], e[13], len - doff - bl, soc.Pc(), soc.Lr());
                    for (int i = 0; i < 96; i++) { uint32_t v = soc.Peek32(soc.Sp() + i * 4); if ((v & 1) && v > 0x8000 && v < 0xc0000) fprintf(stderr, " %08x", v); }
                    fprintf(stderr, "\n");
                }
            }
        }
        else WLOG("[wifi] host frame chan %d len %d\n", chan, len);
        /* The window's end reaches the firmware only in a frame from the chip. When the chip has nothing to send
           (no network: no data, no clock reports) and the firmware has nearly used the window up, a frame of
           the header alone carries the new end. Without it the firmware's driver waits for room for good: it
           sent its last input reports and then its stand-by settings never came.
           ASSUMPTION: when the real chip sends such a frame (here: two frames of room left). */
        if (rxq_n == 0 && uint8_t(told_maxseq - f[4]) <= 2) ChipSend(2, nullptr, 0);
    }

    int polls = 0;
    void ChipTick(void) {
        if (scan_pending && !--scan_pending) Event(26, 0, 0, 0);   /* WLC_E_SCAN_COMPLETE */
        if (wake_pending && !--wake_pending) Event(79, 0, 0, 0);   /* WLC_E_WOWL_WAKE_IND in this chip */
        if (join_pending && !--join_pending) {
            /* Successful WPA2-PSK join. The firmware's handler (LVC 0x1d7cc) sets one flag bit per event:
               ASSOC bit0, LINK bit2, SET_SSID bit1 / JOIN bit3 (only after LINK), PSK_SUP keyed bit4 (only after
               LINK); with WPA it declares the link up once all of 0x1f are set (check at 0x1dbee). */
            {
                Station::Network net;
                int why = station.Scan(net) ? station.Join(mac, join_ssid, join_ssid_len, join_key, join_key_len) : 1;
                if (why) {
                    /* ASSUMPTION: a join that fails is reported as SET_SSID with status 3 (no network found), 1 otherwise */
                    fprintf(stderr, "[air] join refused (%s)\n", why == 1 ? "no such network up" : why == 2 ? "wrong network name" : why == 3 ? "wrong key" : "full");
                    Event(0, why <= 2 ? 3 : 1, 0, 0);
                    return;
                }
                memcpy(wifi_bssid, net.bssid, 6);
                fprintf(stderr, "[air] at %.2f s of the GamePad's time: joined the console's network\n", soc.Now() / 108e6);
            }
            Event(7, 0, 0, 0);          /* WLC_E_ASSOC */
            Event(16, 0, 0, 1);         /* WLC_E_LINK, flags: link up */
            Event(0, 0, 0, 0);          /* WLC_E_SET_SSID, success */
            Event(1, 0, 0, 0);          /* WLC_E_JOIN */
            Event(46, 6, 0, 0);         /* WLC_E_PSK_SUP, WLC_SUP_KEYED */
            linked = true;
        }
        if (++polls >= 256) { polls = 0; station.Poll(); }
        if (arm_running && !f2_ready) {
            f2_ready = true;
            WLOG("[wifi] dongle firmware 'ready'\n");
            /* firmware-ready mailbox: SDPCM protocol version 4 */
            coreregs[C_SDIO][SD_TOHOSTMBDATA / 4] = (4u << 16) | 0x8;
            PostHostInterrupt(I_HMB_HOST_INT);
        }
    }

    /* ---------------------------------------------------------------- SDIO functions */
    uint8_t F0Read(uint32_t a) {
        if (a >= 0x1000 && a < 0x5000) return cis[a - 0x1000];
        if (a < sizeof cccr) {
            if (a == 0x03) return cccr[0x02] & (0x02 | (f2_ready ? 0x04 : 0));     /* IORDY */
            if (a == 0x05) {                                                       /* INTPEND */
                uint32_t s = coreregs[C_SDIO][SD_INTSTATUS / 4] & coreregs[C_SDIO][SD_HOSTINTMASK / 4];
                return s ? 0x02 : 0;
            }
            return cccr[a];
        }
        return 0;
    }
    void F0Write(uint32_t a, uint8_t v) {
        if (a < sizeof cccr) {
            if (a == 0x06 && (v & 0x08)) { WLOG("[wifi] card reset\n"); }
            cccr[a] = v;
            CardInterruptUpdate();
        }
    }

    uint8_t F1Read(uint32_t a) {
        if (a < 0x10000) return (f1regs[0x09] & 0x08) ? 0xff : CoreRead8(sbwindow + (a & 0x7fff));
        if (a != 0x1000e) WLOG("[wifi] f1 reg %05x read -> %02x\n", a, a - 0x10000 < sizeof f1regs ? f1regs[a - 0x10000] : 0);
        if (a - 0x10000 < sizeof f1regs) {
            uint32_t r = a - 0x10000;
            if (r == 0x0e) {   /* CHIPCLKCSR */
                uint8_t v = f1regs[r];
                if (v & 0x09) v |= 0x40;          /* ALP available */
                if (v & 0x12) v |= 0xc0;          /* HT available */
                return v;
            }
            return f1regs[r];
        }
        return 0;
    }
    void F1Write(uint32_t a, uint8_t v) {
        if (a < 0x10000) { CoreWrite8(sbwindow + (a & 0x7fff), v); return; }
        uint32_t r = a - 0x10000;
        if (r < sizeof f1regs) {
            f1regs[r] = v;
            WLOG("[wifi] f1 reg %05x <- %02x (ram written so far %u)\n", a, v, ram_written);
            if (r >= 0x0a && r <= 0x0c)
                sbwindow = ((f1regs[0x0a] & 0x80) << 8) | (f1regs[0x0b] << 16) | ((uint32_t)f1regs[0x0c] << 24);
        }
    }

    /* multi-byte F1 access (4-byte aligned register accesses through the window) */
    void F1ReadBlock(uint32_t a, uint8_t *buf, int n, bool inc) {
        if (a < 0x10000 && (f1regs[0x09] & 0x08)) { memset(buf, 0xff, n); return; }
        if (a < 0x10000 && n == 4 && !(a & 3)) {
            uint32_t v = CoreRead32(sbwindow + (a & 0x7fff));
            memcpy(buf, &v, 4); return;
        }
        for (int i = 0; i < n; i++) buf[i] = F1Read(inc ? a + i : a);
    }
    void F1WriteBlock(uint32_t a, const uint8_t *buf, int n, bool inc) {
        if (a < 0x10000 && (f1regs[0x09] & 0x08)) return;
        if (a < 0x10000 && n == 4 && !(a & 3)) {
            uint32_t v; memcpy(&v, buf, 4);
            CoreWrite32(sbwindow + (a & 0x7fff), v); return;
        }
        for (int i = 0; i < n; i++) F1Write(inc ? a + i : a, buf[i]);
    }

    void F2ReadBlock(uint8_t *buf, int n) {
        memset(buf, 0, n);
        if (cur_pos < 0) {
            if (!rxq_n) return;
            cur_pos = 0;
        }
        Frame *f = &rxq[rxq_head];
        int left = f->len - cur_pos;
        int k = left < n ? left : n;
        if (k > 0) memcpy(buf, f->data + cur_pos, k);
        cur_pos += n;
        if (cur_pos >= f->len) {
            cur_pos = -1;
            rxq_head = (rxq_head + 1) % MAXFRAMES; rxq_n--;
            if (!rxq_n) coreregs[C_SDIO][SD_INTSTATUS / 4] &= ~I_HMB_FRAME_IND;
        }
    }
    void F2WriteBlock(const uint8_t *buf, int n) {
        if (txlen + n > (int)sizeof txbuf) txlen = 0;
        memcpy(txbuf + txlen, buf, n);
        txlen += n;
        int flen = txbuf[0] | (txbuf[1] << 8);
        if (txlen >= flen && flen >= 12) { FrameFromHost(txbuf, flen); txlen = 0; }
        else if (flen < 12) txlen = 0;
    }

    bool CardInterruptPending(void) const {
        if (!(cccr[0x04] & 0x01)) return false;     /* master interrupt enable */
        uint32_t s = coreregs[C_SDIO][SD_INTSTATUS / 4] & coreregs[C_SDIO][SD_HOSTINTMASK / 4];
        return s && (cccr[0x04] & 0x02);
    }

    /* ======================================================================= the card's side of the slot */
    void CardInterruptUpdate(void) {}       /* (the host reads the line when it needs it) */

    uint8_t Direct(bool write, uint32_t fn, uint32_t addr, uint8_t d) override {
        if (write) { if (fn == 0) F0Write(addr, d); else if (fn == 1) F1Write(addr, d); }
        return fn == 0 ? F0Read(addr) : fn == 1 ? F1Read(addr) : 0;
    }
    void Read(uint32_t fn, uint32_t addr, bool inc, uint8_t *out, uint32_t n) override {
        if (fn == 1) F1ReadBlock(addr, out, (int)n, inc);
        else if (fn == 2) F2ReadBlock(out, (int)n);
        else for (uint32_t i = 0; i < n; i++) out[i] = F0Read(addr + (inc ? i : 0));
    }
    void Write(uint32_t fn, uint32_t addr, bool inc, const uint8_t *in, uint32_t n) override {
        if (fn == 1) F1WriteBlock(addr, in, (int)n, inc);
        else if (fn == 2) F2WriteBlock(in, (int)n);
        else for (uint32_t i = 0; i < n; i++) F0Write(addr + (inc ? i : 0), in[i]);
    }
    bool Interrupt() const override { return CardInterruptPending(); }

    void Tick() { ChipTick(); }

    explicit Impl(Services& soc) : soc(soc) {
        /* CCCR */
        cccr[0x00] = 0x32;              /* CCCR rev 2, SDIO rev 3 */
        cccr[0x01] = 0x02;
        cccr[0x08] = 0x02;              /* supports multi-block */
        cccr[0x09] = 0x00; cccr[0x0a] = 0x10; cccr[0x0b] = 0x00;    /* common CIS at 0x1000 */
        cccr[0x13] = 0x01;              /* supports high speed */
        for (int f = 1; f <= 2; f++) {
            cccr[f * 0x100 + 0x00] = 0x00;
            uint32_t p = 0x1000 + f * 0x1000;
            cccr[f * 0x100 + 0x09] = uint8_t(p); cccr[f * 0x100 + 0x0a] = uint8_t(p >> 8); cccr[f * 0x100 + 0x0b] = uint8_t(p >> 16);
        }
        static const uint8_t ccis[] = { 0x20, 0x04, 0xd0, 0x02, 0x19, 0x43,  0x21, 0x02, 0x0c, 0x00,
                                        0x22, 0x04, 0x00, 0x00, 0x08, 0x32, 0xff };
        memcpy(cis, ccis, sizeof ccis);
        for (int f = 1; f <= 2; f++) {
            static const uint8_t fcis[] = { 0x20, 0x04, 0xd0, 0x02, 0x19, 0x43, 0xff };
            memcpy(cis + f * 0x1000, fcis, sizeof fcis);
        }
    }
};

Wifi::Wifi(Services& soc) : impl_(new Impl(soc)) {}
Wifi::~Wifi() = default;
void Wifi::Tick() { impl_->Tick(); }
void Wifi::AirTime(uint64_t t) { impl_->AirTime(t); }
bool Wifi::WakeFilter(uint8_t own[6], uint8_t from[6]) const {
    memcpy(own, impl_->mac, 6); memcpy(from, impl_->wake_from, 6);
    return impl_->wake_filter;
}
void Wifi::SetWakeMemory(const std::string& path) { impl_->wake_path = path; }
bool Wifi::LoadWakeMemory(const std::string& path) {
    impl_->wake_path = path;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t b[7] = {};
    const size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n != sizeof b || b[0] == 0) return false;
    impl_->wake_filter = true;
    memcpy(impl_->wake_from, b + 1, 6);
    return true;
}
Station& Wifi::Radio() { return impl_->station; }
soc::SdioCard& Wifi::Card() { return *impl_; }

} // namespace gamepad
