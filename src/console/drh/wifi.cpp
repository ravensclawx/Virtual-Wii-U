// See wifi.h.
#include "debug/switches.h"
#include "console/drh/wifi.h"
#include "air/air.h"
#include "host/radio/usb_air_bridge.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace console {

namespace {
uint32_t Le32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
void PutLe32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }
bool AirTrace() { static const bool t = debug::Value("drh.air") != nullptr; return t; }
bool& WakeListening() { static bool on = false; return on; }

// Broadcom wowl_pkt: 16-bit payload length (25), 6-byte DA, 16-bit kind (1 = magic, 2 = pattern),
// then wl_wowl_pattern_t (masksize, offset, patternoffset, patternsize, [id,] extrasize) + pattern + extra bytes.
// Offset counts from the start of the 14-byte 802.3 header (offset 15 -> plaintext byte 1; byte 7 = wake type 1/2).
void SendWakeOverRadio(const uint8_t own[6], const uint8_t* p, size_t n) {
    if (n < 10) return;
    const uint16_t len = uint16_t(p[0] | (p[1] << 8));
    const uint16_t kind = uint16_t(p[8] | (p[9] << 8));
    std::vector<uint8_t> e(14, 0);
    std::memcpy(e.data(), p + 2, 6);
    std::memcpy(e.data() + 6, own, 6);
    if (kind & 2) {
        if (n < 10 + 20) return;
        auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, p + 10 + at, 4); return v; };
        const uint32_t offset = u32(4), patternAt = u32(8), size = u32(12);
        const uint32_t extra = (patternAt >= 24 && n >= 10 + 24) ? u32(20) : u32(16);
        e.resize(14 + size_t(len), 0);
        const size_t total = size_t(size) + size_t(extra);
        if (10 + size_t(patternAt) + size > n) return;
        const size_t copyLen = (10 + size_t(patternAt) + total <= n) ? total : size_t(size);
        if (offset >= 14 && offset + copyLen <= e.size()) std::memcpy(e.data() + offset, p + 10 + patternAt, copyLen);
        e[12] = uint8_t(len >> 8); e[13] = uint8_t(len);
    } else if (kind & 1) {
        e[12] = 0x08; e[13] = 0x42;
        e.insert(e.end(), 6, 0xFF);
        for (int i = 0; i < 16; i++) e.insert(e.end(), p + 2, p + 8);
    } else {
        return;
    }
    const std::vector<uint8_t>& k = ModuleMemory().wakeKey;
    if (k.size() < 24 || k[4] != 16) { std::printf("[DRH] Wi-Fi chip: no wake key, the wake packet is not sent\n"); return; }
    host::radio::UsbAirBridge::Instance().SendWakePacket(e.data(), e.size(), &k[8]);
}
}

// A frame for the host on function 2: the bus header, then the given bytes.
void DrhWifi::ToHost(uint8_t channel, const std::vector<uint8_t>& body) {
    // Data frames carry 2 more bytes after the 12-byte header (data offset 14), which puts the IP header on a
    // 4-byte boundary: the firmware's IP stack reads addresses with word loads and threw every packet away
    // without them (0x38260). The firmware's own data frames come with the same offset (seen on this bus).
    const size_t head = channel == 2 ? 14 : 12;
    std::vector<uint8_t> f(head + body.size());
    const uint32_t total = uint32_t(f.size());
    f[0] = uint8_t(total); f[1] = uint8_t(total >> 8); f[2] = uint8_t(~total); f[3] = uint8_t(~total >> 8);
    // Byte 9 tells the host how far its own sequence numbers may run before it must wait for the next frame
    // from the chip. With a window of 2 the firmware stalled as soon as it sent two frames in a row with
    // nothing coming back (the end of the pairing exchange, then a command: seen as "still retrying IOCTL").
    // A command's answer still carried a window of 2 after that: the firmware sets "lifetime" at every key
    // frame, so the key frame's packets had a window of one; its driver task ran after each packet without
    // sending (timed: 0x2c070 entered every 105 us, nothing on the bus), and its queue of 10 dropped the rest.
    // ASSUMPTION: the real chip's window is not known; 64 here, in every frame.
    f[4] = txSeq++; f[5] = channel; f[7] = uint8_t(head); f[9] = uint8_t(lastHostSeq + 64);
    windowEnd = f[9];
    std::memcpy(&f[head], body.data(), body.size());
    if (rx.empty()) rxReadyAt = *clock + (body.empty() ? kAnswerDelay / 20 : kAnswerDelay);   // (a window refill: 50 us)
    rx.push_back(std::move(f));
}
// An event, as the firmware's parser takes it (0x28966): an Ethernet frame of type 0x886C; the vendor bytes
// 00 10 18 at +0x13, the word 1 at +0x16, then a 0x30-byte message: the event's number at +4 and the data's
// length at +0x14, both big-endian, the station's address at +0x18; data from +0x48 of the frame. The
// numbers are the firmware's own (its handler's messages, 0xe072): 8 a station associated, 12 it left.
void DrhWifi::Event(uint32_t number, const uint8_t* sta, const uint8_t* data, size_t dataLen) {
    std::vector<uint8_t> b(4 + 0x48 + dataLen, 0);
    b[0] = 0x20;                                           // the 4-byte data header in front (version 2)
    uint8_t* e = &b[4];
    std::memcpy(e, mac, 6); std::memcpy(e + 6, mac, 6); e[12] = 0x88; e[13] = 0x6C;
    e[14] = 0x80; e[15] = 0x01; e[17] = 0x3A; e[18] = 2; e[0x13] = 0x00; e[0x14] = 0x10; e[0x15] = 0x18; e[0x17] = 1;
    uint8_t* m = e + 0x18;
    m[1] = 1; m[7] = uint8_t(number); std::memcpy(m + 0x18, sta, 6); std::memcpy(m + 0x1E, "wl0", 3);
    if (dataLen) { m[0x16] = uint8_t(dataLen >> 8); m[0x17] = uint8_t(dataLen); std::memcpy(e + 0x48, data, dataLen); }
    ToHost(1, b);
}

// The network's clock (the 802.11 TSF, microseconds). The firmware keeps its own microsecond clock (0xF0000408)
// in step with it: event 82's handler (0xe63a) takes the word at +8 of the data (lowest byte first, read by 0x54098) as the time
// (to 0x5e138), and 0xcd32 sets its clock from it when they are over 8 ms apart, else trims it by the
// middle of 20 samples. Video packets carry that clock (0x582c at 0x790e), and the GamePad's firmware does
// the same with its chip's event 82 and starts each picture by it.
// ASSUMPTION: the stand-in's clock is the chip's time since power-on; the event comes every 100 ms while the
// network is up; the words at +0x10 and +0x14 hold the 64-bit value (the handler only prints them). The same
// value goes on the air ('T' and 8 bytes, little-endian) in place of the beacons that carry it on a radio.
// On the air it goes every millisecond: the GamePad's thread keeps its own time in step with it, as two
// devices' clocks run at one rate and two programs do not.
void DrhWifi::TimeTick() {
    if (*clock < tsfNext) return;
    tsfNext = *clock + 108000u;
    if (wakeDoneAt && *clock >= wakeDoneAt) { wakeDoneAt = 0; Event(81, wakeTo); }
    if (!(up && apMode)) return;
    auto& usbAir = host::radio::UsbAirBridge::Instance();
    const bool sendEvent82 = (tsfCount++ % 100u == 0);
    if (usbAir.Active()) {
        // Use the jitter-free guest-to-TSF clock anchored by scheduler.cpp to hardware REG_TSFTR
        // (zero USB stalls on DRH CPU, zero hitch/sleep jitter in DRH's 0xF0000408 timer).
        if (sendEvent82) {
            const uint64_t deliveryUs = (*clock + (rx.empty() ? kAnswerDelay : 0u)) / 108u;
            const uint64_t t = usbAir.GuestTsfUs(deliveryUs);
            uint8_t dd[0x18] = {};
            for (int i = 0; i < 4; i++) { dd[8 + i] = dd[0x14 + i] = uint8_t(t >> (8 * i)); dd[0x10 + i] = uint8_t(t >> (32 + 8 * i)); }
            Event(82, mac, dd, sizeof dd);
        }
        return;
    }
    const uint64_t t = *clock / 108u;
    if (sendEvent82) {
        uint8_t dd[0x18] = {};
        for (int i = 0; i < 4; i++) { dd[8 + i] = dd[0x14 + i] = uint8_t(t >> (8 * i)); dd[0x10 + i] = uint8_t(t >> (32 + 8 * i)); }
        Event(82, mac, dd, sizeof dd);
    }
    if (stations.empty()) return;
    uint8_t m[9] = { 'T' };
    for (int i = 0; i < 8; i++) m[1 + i] = uint8_t(t >> (8 * i));
    air_put(AIR_STATION, m, sizeof m);
}

void DrhWifi::AirPoll() {
    auto& usbAir = host::radio::UsbAirBridge::Instance();
    if (usbAir.Active()) {
        const uint32_t chanspec = (vars.count("chanspec") && vars["chanspec"].size() >= 2)
            ? (vars["chanspec"].size() >= 4 ? Le32(vars["chanspec"].data())
                                            : uint32_t(vars["chanspec"][0] | (vars["chanspec"][1] << 8)))
            : 0u;
        const uint32_t most = (vars.count("maxassoc") && vars["maxassoc"].size() >= 4)
            ? Le32(vars["maxassoc"].data()) : 1u;
        const uint8_t* bssid = (vars.count("cur_etheraddr") && vars["cur_etheraddr"].size() >= 6)
            ? vars["cur_etheraddr"].data() : mac;
        usbAir.SyncApState(up, apMode, bssid, ssid, wsec, wpaAuth, key, chanspec, most, elements);

        host::radio::UsbAirEvent ev;
        for (int guard = 0; guard < 64 && usbAir.PollEvent(ev); guard++) {
            if (ev.type == host::radio::UsbAirEvent::Type::StationJoined) {
                auto it = std::find_if(stations.begin(), stations.end(), [&](const Station& st) {
                    return std::memcmp(st.mac, ev.mac, 6) == 0;
                });
                if (it == stations.end()) {
                    Station st;
                    std::memcpy(st.mac, ev.mac, 6);
                    stations.push_back(st);
                }
                Event(8, ev.mac);
                if (ev.wpa2Ready || wsec != 0) Event(80, ev.mac);
                std::printf("[DRH] USB Wi-Fi: at %.2f s real GamePad %02x:%02x:%02x:%02x:%02x:%02x joined \"%s\"%s\n",
                            double(*clock) / 108e6, ev.mac[0], ev.mac[1], ev.mac[2], ev.mac[3], ev.mac[4], ev.mac[5],
                            ssid.c_str(), ev.wpa2Ready ? " (WPA2-CCMP)" : " (Open/WPS)");
            } else if (ev.type == host::radio::UsbAirEvent::Type::StationLeft) {
                Leave(ev.mac);
            } else if (ev.type == host::radio::UsbAirEvent::Type::EthernetRx && ev.ethFrame.size() >= 14) {
                const bool known = std::any_of(stations.begin(), stations.end(), [&](const Station& st) {
                    return std::memcmp(st.mac, ev.ethFrame.data() + 6, 6) == 0;
                });
                if (!known) continue;
                std::vector<uint8_t> b(4 + ev.ethFrame.size(), 0);
                b[0] = 0x20;
                std::memcpy(&b[4], ev.ethFrame.data(), ev.ethFrame.size());
                ToHost(2, b);
                airFromStations++;
            }
        }
        return;
    }

    uint8_t d[2048];
    for (int guard = 0; guard < 64; guard++) {
        const ssize_t n = air_get(AIR_ACCESS_POINT, d, sizeof d);
        if (n <= 0) break;
        auto reply = [&](const std::vector<uint8_t>& r) { air_put(AIR_STATION, r.data(), int(r.size())); };
        if (d[0] == 'S') {
            std::vector<uint8_t> r = { 'N', uint8_t(up && apMode) };
            r.resize(10); PutLe32(&r[2], wsec); PutLe32(&r[6], wpaAuth);
            r.insert(r.end(), mac, mac + 6);
            r.push_back(uint8_t(ssid.size())); r.insert(r.end(), ssid.begin(), ssid.end());
            // On the air each is a vendor element: number 0xDD, length, contents. The firmware leaves the number
            // as 0 in what it writes (seen), so the chip must be the one that puts it there.
            for (const auto& e : elements) if (e.size() > 6) { r.push_back(0xDD); r.insert(r.end(), e.begin() + 5, e.end()); }
            reply(r);
        } else if (d[0] == 'J' && n >= 9) {
            const size_t nl = d[7]; if (size_t(n) < 9 + nl) continue;
            const size_t kl = d[8 + nl]; if (size_t(n) < 9 + nl + kl) continue;
            const std::string name(reinterpret_cast<char*>(d + 8), nl), k(reinterpret_cast<char*>(d + 9 + nl), kl);
            uint8_t why = 0;
            if (!(up && apMode)) why = 1; else if (name != ssid) why = 2; else if (wsec != 0 && k != key) why = 3;
            const uint32_t most = vars.count("maxassoc") && vars["maxassoc"].size() >= 4 ? Le32(vars["maxassoc"].data()) : 1u;
            auto it = std::find_if(stations.begin(), stations.end(), [&](const Station& st) { return !std::memcmp(st.mac, d + 1, 6); });
            if (!why && it == stations.end() && stations.size() >= most) why = 4;
            if (why) { reply({ 'R', why }); std::printf("[DRH] Wi-Fi chip: a station was refused (%s)\n", why == 1 ? "no network up" : why == 2 ? "wrong network name" : why == 3 ? "wrong key" : "full"); continue; }
            if (it == stations.end()) { Station st; std::memcpy(st.mac, d + 1, 6); stations.push_back(st); }
            reply({ 'A' });
            Event(8, d + 1);
            // On a secured network the firmware passes over the association (0xe8d2: skipped when its
            // security setting is 0x80) and takes the station as there on event 80, its "WPA2_IND": the chip's
            // own key exchange with the station is done. This air has no key exchange; the key was compared
            // above, so the event follows at once.
            if (wsec != 0) Event(80, d + 1);
            std::printf("[DRH] Wi-Fi chip: at %.2f s station %02x:%02x:%02x:%02x:%02x:%02x joined \"%s\"\n", double(*clock) / 108e6, d[1], d[2], d[3], d[4], d[5], d[6], ssid.c_str());
        } else if (d[0] == 'L' && n >= 7) {
            Leave(d + 1);
        } else if (d[0] == 'D' && n > 15) {
            const bool known = std::any_of(stations.begin(), stations.end(), [&](const Station& st) { return !std::memcmp(st.mac, d + 7, 6); });
            if (!known) continue;                           // only a joined station's frames come in
            if (AirTrace()) {
                // (the GamePad's input reports, UDP port 50022, come 180 times a second: only the first few)
                static unsigned hid; const bool isHid = n > 38 && d[37] == 0xC3 && d[38] == 0x66;
                if (!isHid || hid++ < 3) { std::printf("[DRH] air: from station, %zd bytes:", n - 1); for (ssize_t i = 1; i < n && i < 81; i++) std::printf(" %02x", d[i]); std::printf("\n"); }
            }
            std::vector<uint8_t> b(4 + size_t(n - 1), 0);
            b[0] = 0x20;
            std::memcpy(&b[4], d + 1, size_t(n - 1));
            ToHost(2, b);
            airFromStations++;
        }
    }
}

void DrhWifi::Leave(const uint8_t* sta) {
    auto it = std::find_if(stations.begin(), stations.end(), [&](const Station& st) { return !std::memcmp(st.mac, sta, 6); });
    if (it == stations.end()) return;
    std::printf("[DRH] Wi-Fi chip: station %02x:%02x:%02x:%02x:%02x:%02x left\n", sta[0], sta[1], sta[2], sta[3], sta[4], sta[5]);
    stations.erase(it);
    Event(12, sta);
}

// An Ethernet frame the firmware sends: to the station it names, or to all of them.
void DrhWifi::ToAir(const uint8_t* e, size_t n) {
    airFrames++;
    if (n < 14) return;
    if (AirTrace() && n > 50 && e[12] == 8 && e[13] == 0 && e[23] == 17 && (e[36] << 8 | e[37]) == 50121) {   // sound packets
        static int left = 0; static uint32_t lastTs = 0; static int lastSeq = -1;
        const uint8_t* a = e + 42; const int seq = (a[0] & 3) << 8 | a[1]; const uint32_t ts = uint32_t(a[4]) | a[5] << 8 | a[6] << 16 | uint32_t(a[7]) << 24;
        const bool odd = lastSeq >= 0 && (((seq - lastSeq) & 1023) != 1);
        if (odd && left < 6) left = 6;
        if (++airSound % 2000 < 4) left = std::max(left, 1);
        if (left) { left--; std::printf("[DRH] sound packet %d bytes: %02x %02x %02x %02x seq %d (last %d) time %u (+%d)\n", int(n - 42), a[0], a[1], a[2], a[3], seq, lastSeq, ts, int(ts - lastTs)); }
        if ((a[0] & 0x10) && n > 42 + 8 + 48) { static int shown = 0; if (shown < 6 && seq % 50 == 0) { shown++; std::printf("[DRH] one-channel packet, samples:"); for (int i = 0; i < 20; i++) std::printf(" %d", int16_t(a[8 + i * 2] | a[9 + i * 2] << 8)); std::printf("\n"); } }
        lastSeq = seq; lastTs = ts;
    }
    auto& usbAir = host::radio::UsbAirBridge::Instance();
    if (usbAir.Active()) {
        usbAir.SendEthernet(e, n);
        return;
    }
    std::vector<uint8_t> m(1 + n); m[0] = 'D'; std::memcpy(&m[1], e, n);
    for (const auto& st : stations)
        if ((e[0] & 1) || !std::memcmp(st.mac, e, 6)) { air_put(AIR_STATION, m.data(), int(m.size())); break; }
}

DrhWifi::DrhWifi() {
    if (WakeListening()) { host::radio::UsbAirBridge::Instance().StopWakeListen(); WakeListening() = false; }
    auto put = [&](uint32_t base, std::initializer_list<uint8_t> d) { uint32_t i = 0; for (uint8_t b : d) f0[base + i++] = b; };
    put(0x009, { 0x00, 0x10, 0x00 });   // card information pointers: the bus driver fails without them (code at 0x261ea)
    put(0x109, { 0x40, 0x10, 0x00 });
    put(0x209, { 0x80, 0x10, 0x00 });
    put(0x1000, { 0x20, 4, 0xD0, 0x02, 0xE5, 0xA8, 0x21, 2, 0x0C, 0x00, 0x22, 4, 0x00, 0x40, 0x00, 0x32, 0xFF });
    put(0x1040, { 0x21, 2, 0x0C, 0x00, 0xFF });
    put(0x1080, { 0x21, 2, 0x0C, 0x00, 0xFF });
}

uint32_t DrhWifi::BpFixed(uint32_t a, bool& known) const {
    known = true;
    if (a == 0x18000000u) return 0x05004319u;      // chip word: 5 cores (count used when the first core's revision is 4 or >= 6)
    if (a == 0x18000004u) return 0x10000000u;
    if (a == 0x18004000u) return 0x00000034u;      // memory core: 3 banks of 256 KiB
    static const uint16_t cores[5] = { 0x800, 0x812, 0x829, 0x82A, 0x80E };  // common, 802.11, SDIO device, processor, memory
    for (uint32_t i = 0; i < 5; i++)
        if (a == 0x18000FFCu + i * 0x1000u) { const uint32_t rev = cores[i] == 0x800 ? 31u : 5u; return 0x42430000u | uint32_t(cores[i]) << 4 | (rev & 15u) | (rev >> 4) << 12; }
    known = false;
    return 0;
}
uint32_t DrhWifi::BpRead(uint32_t a) {
    a &= ~3u;
    if (a < ram.size()) return Le32(&ram[a]);
    if (a == 0x18002020u) return (bp.count(a) ? bp[a] : 0u) | (IrqToHost() ? 0x40u : 0u);   // SDIO core status: bit 6 = frame waiting
    auto it = bp.find(a);
    if (it != bp.end()) return it->second;
    bool known; return BpFixed(a, known);
}
void DrhWifi::BpWrite(uint32_t a, uint32_t v) {
    a &= ~3u;
    if (a < ram.size()) { PutLe32(&ram[a], v); return; }
    if (a == 0x18002020u) { bp[a] = (bp.count(a) ? bp[a] : 0u) & ~v; return; }   // write 1 to clear
    bp[a] = v;
}
uint32_t DrhWifi::Window() const {
    auto g = [&](uint32_t r) { auto it = f1.find(r); return it == f1.end() ? 0u : uint32_t(it->second); };
    return g(0x1000A) << 8 | g(0x1000B) << 16 | g(0x1000C) << 24;
}
uint8_t DrhWifi::Direct(bool write, uint32_t fn, uint32_t addr, uint8_t data) {
    auto& reg = fn == 0 ? f0 : f1;
    if (!write) { auto it = reg.find(addr); return it == reg.end() ? 0 : it->second; }
    reg[addr] = data;
    if (fn == 0 && addr == 2) reg[3] = data;                                   // enabled functions report ready at once
    if (fn == 1 && addr == 0x1000E) reg[addr] = uint8_t(data | ((data & 0x18) ? 0xC0 : 0));  // clocks granted at once
    return reg[addr];
}
// Block of bytes read from / written to the card (CMD53).
void DrhWifi::Read(uint32_t fn, uint32_t addr, bool incr, uint8_t* out, uint32_t n) {
    if (fn == 2) {
        std::memset(out, 0, n);
        if (rx.empty()) return;
        auto& f = rx.front();
        const size_t take = std::min<size_t>(n, f.size() - rxPos);
        if (AirTrace() && f.size() > 5 && (f[5] != 2 || f.size() != 188 || rxPos)) std::printf("[DRH] bus: at %.2f ms read of %u at %zu of a %zu-byte frame on channel %u, %zu queued\n", double(*clock) / 108000.0, n, rxPos, f.size(), f[5], rx.size());
        std::memcpy(out, f.data() + rxPos, take);
        rxPos += take;
        if (rxPos >= f.size()) { rx.pop_front(); rxPos = 0; }
        return;
    }
    if (fn == 1 && (addr & 0x8000u)) {
        const uint32_t base = Window() | (addr & 0x7FFFu);
        for (uint32_t i = 0; i < n; i++) { const uint32_t a = base + (incr ? i : 0); out[i] = uint8_t(BpRead(a) >> ((a & 3u) * 8u)); }
        return;
    }
    for (uint32_t i = 0; i < n; i++) out[i] = Direct(false, fn, addr + (incr ? i : 0), 0);
}
void DrhWifi::Write(uint32_t fn, uint32_t addr, bool incr, const uint8_t* in, uint32_t n) {
    if (fn == 2) { HostFrame(in, n); return; }
    if (fn == 1 && (addr & 0x8000u)) {
        const uint32_t base = Window() | (addr & 0x7FFFu);
        if (!(base & 3u) && !(n & 3u)) { for (uint32_t i = 0; i < n; i += 4) BpWrite(base + (incr ? i : 0), Le32(in + i)); return; }
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t a = base + (incr ? i : 0), sh = (a & 3u) * 8u;
            BpWrite(a, (BpRead(a) & ~(0xFFu << sh)) | uint32_t(in[i]) << sh);
        }
        return;
    }
    for (uint32_t i = 0; i < n; i++) Direct(true, fn, addr + (incr ? i : 0), in[i]);
}
// A frame from the host on function 2: 12-byte header (length, ~length, sequence, channel, .., data offset),
// then on channel 0 a control message: command, length, flags, status, payload.
void DrhWifi::HostFrame(const uint8_t* d, uint32_t n) {
    if (n < 12) { if (AirTrace()) std::printf("[DRH] bus: a write of %u bytes on function 2 is no frame\n", n); return; }
    const uint32_t len = d[0] | d[1] << 8, chan = d[5] & 0x0Fu, doff = d[7];
    if (AirTrace() && uint8_t(d[4] - lastHostSeq) != 1 && hostFrames) std::printf("[DRH] bus: the host's sequence went from %u to %u\n", lastHostSeq, d[4]);
    hostFrames++;
    if (len > n || doff + 16u > len) { if (AirTrace()) std::printf("[DRH] bus: frame not taken: length %u in a write of %u, data offset %u, channel %u\n", len, n, doff, chan); lastHostSeq = d[4]; return; }
    lastHostSeq = d[4];
    // The window only moves when a frame goes to the host. When a quarter of it is used and nothing else is
    // on its way, an empty data frame carries the new window: the host's driver takes the header's window
    // and throws the frame away ("dhdsdio_readframes"). ASSUMPTION: how the real chip refills it is not known.
    if (uint8_t(windowEnd - lastHostSeq) <= 48 && rx.empty()) ToHost(2, {});
    if (chan != 0) {
        // Data: a 4-byte header (its last byte counts extra words before the frame), then an Ethernet frame.
        if (chan == 2 && doff + 4u <= len) {
            const uint32_t at = doff + 4u + 4u * d[doff + 3];
            if (at + 14u <= len) {
                if (AirTrace()) { static bool once; if (!once) { once = true; std::printf("[DRH] air: the firmware's data frames have data offset %u\n", doff); } }
                if (AirTrace()) { std::printf("[DRH] Wi-Fi chip: at %.2f ms frame to the air, %u bytes:", double(*clock) / 108000.0, len - at); for (uint32_t i = at; i < len && i < at + 80; i++) std::printf(" %02x", d[i]); std::printf("\n"); }
                ToAir(d + at, len - at);
            }
        }
        return;
    }
    messages++;
    const uint8_t* cdc = d + doff;
    const uint32_t cmd = Le32(cdc), flags = Le32(cdc + 8);
    std::vector<uint8_t> body(cdc + 16, d + len);
    const bool set = (flags & 2u) != 0;
    std::string name;
    if (cmd == 262 || cmd == 263) name.assign(reinterpret_cast<const char*>(body.data()), strnlen(reinterpret_cast<const char*>(body.data()), body.size()));
    if (trace) {
        std::printf("[DRH] wifi stand-in: command %u flags %x %s (%zu bytes):", cmd, flags, name.c_str(), body.size());
        for (size_t i = name.empty() ? 0 : name.size() + 1; i < body.size() && i < 96; i++) std::printf(" %02x", body[i]);
        std::printf("\n");
    }
    else if (AirTrace() && cmd != 159 && cmd != 127) std::printf("[DRH] air: at %.2f ms command %u %s %s (%zu bytes)\n", double(*clock) / 108000.0, cmd, set ? "set" : "get", name.c_str(), body.size());
    (void)set;
    // Named settings (commands 262 read / 263 write, as the firmware uses them: it reads "wme_ac_ap" and
    // "event_msgs", changes bits and writes them back). The chip keeps what was written and reads give it
    // back; a setting never written reads as zeros, except the address, which comes from the settings text
    // the firmware uploads.
    if (name == "vndr_ie") {
        // The list of extra elements the chip puts in its beacons and probe answers. Written as a command
        // word ("add" or "del"), a count, then per element: where it goes (4 bytes), id, length, contents
        // (seen in what the firmware sends). Read back as the count and the same entries; that layout is
        // an ASSUMPTION, taken from the write format.
        const size_t at = name.size() + 1;
        if (cmd == 263 && body.size() >= at + 8) {
            const bool add = !std::memcmp(&body[at], "add", 3);
            uint32_t count = Le32(&body[at + 4]);
            size_t p = at + 8;
            while (count-- && p + 6 <= body.size()) {
                const size_t len = 6 + body[p + 5];
                if (p + len > body.size()) break;
                std::vector<uint8_t> e(body.begin() + long(p), body.begin() + long(p + len));
                auto it = std::find(elements.begin(), elements.end(), e);
                if (add && it == elements.end()) elements.push_back(e);
                if (!add && it != elements.end()) elements.erase(it);
                p += len;
            }
            if (trace) std::printf("[DRH] Wi-Fi chip: %zu extra beacon elements\n", elements.size());
        } else if (cmd == 262) {
            std::fill(body.begin(), body.end(), 0);
            std::vector<uint8_t> v(4);
            PutLe32(v.data(), uint32_t(elements.size()));
            for (const auto& e : elements) v.insert(v.end(), e.begin(), e.end());
            std::memcpy(body.data(), v.data(), std::min(v.size(), body.size()));
        }
    } else if (cmd == 263 && name == "wsec_key") {
        // The wake key: the firmware makes it when a GamePad is paired (0x1035c) and gives it to the module with
        // the GamePad's address (0xc69c). From then on the firmware only asks the module for it (command 44).
        ModuleMemory().wakeKey.assign(body.begin() + long(std::min(body.size(), name.size() + 1)), body.end());
        ModuleMemory().Save();
        vars[name] = ModuleMemory().wakeKey;
    } else if (cmd == 44 && body.size() >= 0x78 && Le32(&body[0x74]) == 0x80u) {
        // The key with flag 0x80 is asked for (0xc78e): the wake key as it was given.
        const std::vector<uint8_t>& k = ModuleMemory().wakeKey;
        if (!k.empty()) std::memcpy(body.data(), k.data(), std::min(k.size(), body.size()));
    } else if (cmd == 263 && name == "wowl_pkt") {
        // A wake packet for a GamePad whose Wi-Fi chip listens while the GamePad is off. What the listening
        // chip's filter looks at is where the packet comes from (gamepad/wifi.cpp), so that is all the air needs.
        std::vector<uint8_t> m(13, 0xFF); m[0] = 'W'; std::memcpy(&m[1], mac, 6);
        m.insert(m.end(), body.begin() + long(std::min(body.size(), name.size() + 1)), body.end());
        if (m.size() > 13 + 512) m.resize(13 + 512);
        air_put(AIR_STATION, m.data(), int(m.size()));
        std::printf("[DRH] Wi-Fi chip: at %.2f s a wake packet for the GamePad\n", double(*clock) / 108e6);
        if (host::radio::UsbAirBridge::Instance().Active() && body.size() > name.size() + 1) {
            const uint8_t* ownMac = (vars.count("cur_etheraddr") && vars["cur_etheraddr"].size() >= 6)
                ? vars["cur_etheraddr"].data() : mac;
            SendWakeOverRadio(ownMac, body.data() + name.size() + 1, body.size() - (name.size() + 1));
        }
        // Afterwards the chip reports event 81, this firmware's WOWL_WAKE_IND (0xe0bc; the GamePad's chip
        // numbers it 79), with the address the packet went to. The firmware answers the console's wake command
        // only after it and waits for it without end, and a console starts with no GamePad about.
        // ASSUMPTION: so the event says that the packet has gone out, whoever heard it; it comes 100 ms after
        // the setting; the address is the one given with the wake key ("wsec_key" +0x9c).
        wakeDoneAt = *clock + 10800000u;
        const std::vector<uint8_t>& k = ModuleMemory().wakeKey;
        if (k.size() >= 0xA2) std::memcpy(wakeTo, &k[0x9C], 6); else std::memset(wakeTo, 0xFF, 6);
    } else if (cmd == 263 && !name.empty()) {
        vars[name].assign(body.begin() + long(std::min(body.size(), name.size() + 1)), body.end());
    } else if (cmd == 262 && !name.empty()) {
        std::vector<uint8_t> v = vars.count(name) ? vars[name] : std::vector<uint8_t>();
        if (name == "cur_etheraddr" && v.empty()) v.assign(mac, mac + 6);
        std::fill(body.begin(), body.end(), 0);
        std::memcpy(body.data(), v.data(), std::min(v.size(), body.size()));
    } else {
        // Numbered commands. What each means is taken from what the firmware sends with it:
        //   26: length + name of the network; 268: length, flags, key text; 118: 1 = be an access point;
        //   2 / 3 sent around every change (radio up / down); 134, 165: security settings (4, 0x80).
        // Their answers are the request echoed (nothing the firmware read back so far depends on more).
        if (cmd == 26 && body.size() >= 4) { const uint32_t n = std::min<uint32_t>(Le32(body.data()), uint32_t(body.size() - 4)); ssid.assign(reinterpret_cast<const char*>(&body[4]), std::min<uint32_t>(n, 32)); }
        if (cmd == 268 && body.size() >= 4) { const uint32_t n = std::min<uint32_t>(body[0] | body[1] << 8, uint32_t(body.size() - 4)); key.assign(reinterpret_cast<const char*>(&body[4]), n); }
        if (cmd == 118 && body.size() >= 4) apMode = Le32(body.data()) != 0;
        if (cmd == 134 && body.size() >= 4) wsec = Le32(body.data());
        if (cmd == 165 && body.size() >= 4) wpaAuth = Le32(body.data());
        // 25: the network name, asked with 36 bytes and used as a length word and the name (the firmware copies
        // that many bytes from after the word: 0x2d8a2).
        if (cmd == 25 && !set && body.size() >= 36) {
            std::fill(body.begin(), body.end(), 0);
            PutLe32(body.data(), uint32_t(ssid.size())); std::memcpy(&body[4], ssid.data(), std::min<size_t>(ssid.size(), 32));
        }
        // 159: the list of associated stations. The firmware asks with the most it can take in the first word and
        // goes through what comes back as a count and that many 6-byte addresses (0xb47c area). The firmware
        // learns of a GamePad this way; it asks again and again.
        if (cmd == 159 && body.size() >= 4) {
            const uint32_t most = Le32(body.data());
            std::fill(body.begin(), body.end(), 0);
            uint32_t count = 0;
            for (const auto& st : stations) { if (count >= most || 4 + 6 * (count + 1) > body.size()) break; std::memcpy(&body[4 + 6 * count], st.mac, 6); count++; }
            PutLe32(body.data(), count);
            if (AirTrace() && count) { static unsigned shown; if (shown++ < 12) std::printf("[DRH] air: station list asked (room for %u, %zu bytes): %u given\n", most, body.size(), count); }
        }
        // 127: asked per station after the list, with a word and the station's address. ASSUMPTION: it is the
        // signal strength, answered in the word; a station on this air is always near (-40).
        if (cmd == 127 && body.size() >= 10 && std::any_of(stations.begin(), stations.end(), [&](const Station& st) { return !std::memcmp(st.mac, &body[4], 6); })) {
            auto& usbAir = host::radio::UsbAirBridge::Instance();
            const int32_t rssi = usbAir.Active() ? int32_t(usbAir.GetStationRssi(&body[4])) : -40;
            PutLe32(body.data(), uint32_t(rssi));
        }
        if (cmd == 2 || cmd == 3) {
            const bool was = up; up = cmd == 2;
            // The network goes down: its stations are no longer associated, and they are told so (on a radio:
            // a deauthentication, or simply no more beacons).
            if (was && !up) {
                // ASSUMPTION: the chip reports each one to its host as gone (event 12), as when a station leaves
                // by itself. Without it the firmware kept the station in its old state and never started a
                // stream to it when it joined the new network.
                for (const auto& st : stations) { uint8_t m[7] = { 'X' }; std::memcpy(m + 1, st.mac, 6); air_put(AIR_STATION, m, sizeof m); Event(12, st.mac); }
                if (!stations.empty()) std::printf("[DRH] Wi-Fi chip: at %.2f s the network went down with %zu station(s) on it\n", double(*clock) / 108e6, stations.size());
                stations.clear();
            }
            if (up != was && up && apMode && !ssid.empty())
                std::printf("[DRH] Wi-Fi chip: at %.2f s access point up, network \"%s\", security %x/%x, key %s\n", double(*clock) / 108e6, ssid.c_str(), wsec, wpaAuth, key.empty() ? "not set" : "set");
        }
    }
    std::vector<uint8_t> f(12 + 16 + body.size());
    const uint32_t total = uint32_t(f.size());
    f[0] = uint8_t(total); f[1] = uint8_t(total >> 8); f[2] = uint8_t(~total); f[3] = uint8_t(~total >> 8);
    f[4] = txSeq++; f[5] = 0; f[7] = 12; f[9] = uint8_t(lastHostSeq + 64); windowEnd = f[9];   // the same window as every other frame (ToHost)
    std::memcpy(&f[12], cdc, 12);
    PutLe32(&f[24], 0);
    if (!body.empty()) std::memcpy(&f[28], body.data(), body.size());
    if (rx.empty()) rxReadyAt = *clock + kAnswerDelay;
    rx.push_back(std::move(f));
}

// What the module keeps when the GamePad host chip is reset and when the console is off: the wake key. The
// firmware sets it once, at pairing, and expects the module to have it ever after, so on the real module it
// outlasts the console's power. STAND-IN: a file beside the host chip's flash file; ASSUMPTION: the module gives
// the key back in the form it was given.
DrhWifiMemory& ModuleMemory() { static DrhWifiMemory m; return m; }
void DrhWifiMemory::Load(const std::string& file) {
    path = file; wakeKey.clear();
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        uint8_t b[0x100]; const size_t n = std::fread(b, 1, sizeof b, f); std::fclose(f);
        wakeKey.assign(b, b + n);
    }
}
void DrhWifiMemory::Save() const {
    if (path.empty()) return;
    if (FILE* f = std::fopen(path.c_str(), "wb")) { std::fwrite(wakeKey.data(), 1, wakeKey.size(), f); std::fclose(f); }
}

// The module while the console is off. Its wake-on-wireless program (which the firmware commits to the module's
// own flash: "Commiting wowl FW to 43237 flash") keeps listening on the stand-by supply and raises a wake line
// of the console when the GamePad's wake packet comes. That program is not among the dumps.
// STAND-IN: no network is up (a scan finds none, a join is refused); a wake packet addressed to the module is
// reported. ASSUMPTIONS: the module listens whenever the console is off and it holds a wake key;
// the packet is not checked against the key.
bool DrhWifiStandbyPoll() {
    const bool armed = !ModuleMemory().wakeKey.empty();
    static const uint8_t mac[6] = { 0x00, 0x90, 0x4C, 0x51, 0xA8, 0xE5 };
    auto& usbAir = host::radio::UsbAirBridge::Instance();
    bool& listening = WakeListening();
    const std::vector<uint8_t>& k = ModuleMemory().wakeKey;
    if (usbAir.Active() && armed && k.size() >= 0xA2 && k[4] == 16 && !listening) {
        usbAir.ListenForWake(mac, &k[0x9C], &k[8]);
        listening = true;
    }
    if (listening && usbAir.TakeWakeHeard()) {
        listening = false;
        return true;
    }
    uint8_t d[2048];
    bool woken = false;
    for (int guard = 0; guard < 64; guard++) {
        const int n = air_get(AIR_ACCESS_POINT, d, sizeof d);
        if (n <= 0) break;
        if (d[0] == 'S') { uint8_t r[17] = { 'N', 0 }; air_put(AIR_STATION, r, sizeof r); }
        else if (d[0] == 'J') { const uint8_t r[2] = { 'R', 1 }; air_put(AIR_STATION, r, sizeof r); }
        else if (armed && d[0] == 'W' && n >= 13 && !std::memcmp(d + 7, mac, 6)) {
            woken = true;
        }
    }
    return woken;
}

void DrhWifi::PowerOff() {
    auto& usbAir = host::radio::UsbAirBridge::Instance();
    if (usbAir.Active()) {
        usbAir.SyncApState(false, false, mac, "", 0, 0, "", 0, 1, {});
        return;
    }
    for (const auto& st : stations) { uint8_t m[7] = { 'X' }; std::memcpy(m + 1, st.mac, 6); air_put(AIR_STATION, m, sizeof m); }
}

} // namespace console
