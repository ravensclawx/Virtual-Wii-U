// See station.h.
#include "debug/switches.h"
#include "gamepad/station.h"
#include "air/air.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace gamepad {

struct Station::Impl {
    Chip& chip;
    explicit Impl(Chip& chip) : chip(chip) {}

    uint8_t joined_mac[6] = {}; bool joined = false;
    uint64_t sta_rx = 0, sta_tx = 0;
    bool time_have = false;
    /* the access point has gone: the chip tells the firmware that the link is down */
    void Dropped(void) {
        joined = false; time_have = false;
        fprintf(stderr, "[air] the console's network went down\n");
        chip.LinkLost();
    }

    /* a question and its answer (the first byte one of `want`); data frames that arrive meanwhile go on to the pad */
    int Ask(const uint8_t *msg, int n, const char *want, uint8_t *out, int max) {
        for (int tries = 0; tries < 3; tries++) {
            air_put(AIR_ACCESS_POINT, msg, n);
            for (int waits = 0; waits < 20; waits++) {
                if (!air_wait(AIR_STATION, 5)) continue;
                uint8_t d[2048];
                int r = air_get(AIR_STATION, d, sizeof d);
                if (r <= 0) continue;
                if (d[0] == 'D') { if (joined && r > 15) { sta_rx++; chip.FrameIn(d + 1, r - 1); } continue; }
                if (d[0] == 'X') { if (joined && r >= 7 && !memcmp(d + 1, joined_mac, 6)) Dropped(); continue; }
                if (strchr(want, d[0])) { if (r > max) r = max; memcpy(out, d, r); return r; }
            }
        }
        return 0;
    }

    bool Scan(Network *net) {
        uint8_t d[1024];
        int n = Ask((const uint8_t *)"S", 1, "N", d, sizeof d);
        *net = Network{};
        if (n < 17 || !d[1]) return false;
        memcpy(&net->wsec, d + 2, 4); memcpy(&net->wpa, d + 6, 4); memcpy(net->bssid, d + 10, 6);
        net->ssid_len = d[16] > 32 ? 32 : d[16];
        if (17 + net->ssid_len > n) return false;
        memcpy(net->ssid, d + 17, net->ssid_len);
        net->ie_len = n - 17 - net->ssid_len;
        if (net->ie_len > (int)sizeof net->ie) net->ie_len = (int)sizeof net->ie;
        memcpy(net->ie, d + 17 + net->ssid_len, net->ie_len);
        return true;
    }

    int Join(const uint8_t mac[6], const char *ssid, int ssid_len, const uint8_t *key, int key_len) {
        uint8_t m[160], r[8]; int o = 0;
        m[o++] = 'J'; memcpy(m + o, mac, 6); o += 6;
        m[o++] = (uint8_t)ssid_len; memcpy(m + o, ssid, ssid_len); o += ssid_len;
        m[o++] = (uint8_t)key_len; memcpy(m + o, key, key_len); o += key_len;
        int n = Ask(m, o, "AR", r, sizeof r);
        if (n >= 1 && r[0] == 'A') { memcpy(joined_mac, mac, 6); joined = true; return 0; }
        return n >= 2 ? r[1] : 1;                             /* (no answer: no network) */
    }

    void Leave() {
        if (!joined) return;
        uint8_t m[7] = { 'L' }; memcpy(m + 1, joined_mac, 6);
        air_put(AIR_ACCESS_POINT, m, sizeof m);
        joined = false; time_have = false;
    }

    void Send(const uint8_t *eth, int len) {
        uint8_t m[2049];
        if (!joined || len > 2048) return;
        m[0] = 'D'; memcpy(m + 1, eth, len);
        if (debug::Value("pad.air")) { fprintf(stderr, "[air] to the console, %d bytes:", len); for (int i = 0; i < len && i < 32; i++) fprintf(stderr, " %02x", eth[i]); fprintf(stderr, "\n"); }
        air_put(AIR_ACCESS_POINT, m, len + 1);
        sta_tx++;
    }

    /* The network's clock as last heard ('T', every millisecond of the access point's time) and when, on the host's
       clock. The GamePad's thread keeps its own time in step with it (gamepad.cpp, KeepPace): two devices' clocks run at the
       same rate, which two host threads paced separately do not. The access point's time reaches here in bursts (the
       console runs some milliseconds at a time), so the value given to the firmware is not this one but the GamePad's
       own time moved by a fixed amount (gamepad.cpp). */
    uint64_t time_last = 0; double time_host = 0;
    bool Time(uint64_t *t, double *host_us) const {
        if (!time_have || !joined) return false;
        *t = time_last; *host_us = time_host; return true;
    }

    /* Messages are taken in the order of the network's clock: once a 'T' later than the horizon (this program's
       own place on that clock, set by the pacing in gamepad.cpp) has been read, the rest waits on the air. So a frame
       reaches the firmware when its time has come, however unevenly the two host threads run. */
    uint64_t horizon = UINT64_MAX;
    void Horizon(uint64_t t) { horizon = t; }
    void Poll(void) {
        uint8_t d[2048];
        for (int k = 0; k < 64 && chip.Room() > 8 && !(time_have && time_last > horizon); k++) {
            int r = air_get(AIR_STATION, d, sizeof d);
            if (r <= 0) break;
            if (d[0] == 'D' && joined && r > 15) {
                if (debug::Value("pad.air")) { fprintf(stderr, "[air] from the console, %d bytes:", r - 1); for (int i = 1; i < r && i < 33; i++) fprintf(stderr, " %02x", d[i]); fprintf(stderr, "\n"); }
                sta_rx++; chip.FrameIn(d + 1, r - 1);
                static int stat = -1; if (stat < 0) stat = debug::Value("pad.air.stat") != NULL;
                if (stat && r > 43) {                      /* pad.air.stat: datagrams from the console by UDP port, once a second */
                    static unsigned cnt[4]; static double next; static const int ports[3] = { 50120, 50121, 50110 };
                    int port = d[37] << 8 | d[38], k = 3; for (int i = 0; i < 3; i++) if (port == ports[i]) k = i;
                    cnt[k]++;
                    struct timespec t2; clock_gettime(CLOCK_MONOTONIC, &t2); double now = t2.tv_sec + t2.tv_nsec / 1e9;
                    if (now >= next) { fprintf(stderr, "[air] from the console in 1 s: video %u, sound %u, 50110 %u, other %u\n", cnt[0], cnt[1], cnt[2], cnt[3]); memset(cnt, 0, sizeof cnt); next = now + 1; }
                }
            } else if (d[0] == 'X' && joined && r >= 7 && !memcmp(d + 1, joined_mac, 6)) {
                Dropped();
            } else if (d[0] == 'T' && joined && r >= 9) {
                uint64_t t = 0; for (int i = 0; i < 8; i++) t |= (uint64_t)d[1 + i] << (8 * i);
                struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                time_last = t; time_host = ts.tv_sec * 1e6 + ts.tv_nsec / 1e3; time_have = true;
            }
        }
    }
};

Station::Station(Chip& chip) : impl_(new Impl(chip)) {}
Station::~Station() = default;
bool Station::Scan(Network& net) { return impl_->Scan(&net); }
int Station::Join(const uint8_t mac[6], const char* ssid, int ssidLen, const uint8_t* key, int keyLen) { return impl_->Join(mac, ssid, ssidLen, key, keyLen); }
void Station::Send(const uint8_t* eth, int len) { impl_->Send(eth, len); }
void Station::Leave() { impl_->Leave(); }
void Station::Wake(const uint8_t from[6], const uint8_t to[6], const uint8_t* contents, int len) {
    uint8_t m[13 + 512];
    if (len < 0 || len > 512) return;
    m[0] = 'W'; memcpy(m + 1, from, 6); memcpy(m + 7, to, 6); memcpy(m + 13, contents, size_t(len));
    air_put(AIR_ACCESS_POINT, m, 13 + len);
}
void Station::Poll() { impl_->Poll(); }
void Station::Horizon(uint64_t t) { impl_->Horizon(t); }
bool Station::Time(uint64_t& t, double& hostUs) const { return impl_->Time(&t, &hostUs); }

} // namespace gamepad
