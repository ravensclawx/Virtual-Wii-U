#pragma once
// The DRH chip's USB device controller, at 0xE0000000 (the firmware's driver calls itself "usbf"; its code
// is at about 0x33000-0x35800 of the program).
//
// Where this comes from: the driver's code only. Each item below names the routine that shows it. What the
// code does not show (timing, bits it never touches) is not modelled.
//
//   0x0008  control: bit 2 pull-up on / bit 3 off (bus-event task, 0x34d0e and 0x34d5c), bit 5 configured (0x33a36)
//   0x000C  status: bit 0 bus power present, bit 2 suspended, bit 6 high speed (0x34d04, 0x34d92, 0x34dca)
//   0x0014  written by 0x33a16 (the device address, by its caller)
//   0x0020-0x002C  the eight bytes of the last SETUP packet, two per register (0x33c22)
//   0x0030 status / 0x0038 enable / 0x0040 write-1-to-clear: bus events. bit 1 resume, bit 2 suspend, bit 3 bus
//           reset, bit 6 speed known (interrupt handler 0x34bbe, task 0x34cb4; the firmware enables 0x4E)
//   0x0034  one bit per endpoint with an enabled event; 0x003C its enable (0x34c0c)
//   0x0040 + 0x40*n  endpoint n (0 = control pipe, whose first three registers are other things):
//       +0x00 bit 0 on, bit 1 direction, bits 2-3 type, bits 4+ number (0x33d74); +0x04 packet size; +0x08 buffer
//       +0x0C DMA control   +0x10 mode bits
//       +0x14 commands: 0x80 send what was written (0x20: the last word holds one byte), 0x08 stall,
//             0x10 clear stall, 0x02 / 0x01 empty the buffer (0x33b8a, 0x33a64, 0x33df2, 0x33b02)
//       +0x18 state: bit 0 a packet waits to be sent, bit 1 busy, bit 3 stalled (0x33af0, 0x33dd8, 0x33a90)
//       +0x1C events / +0x20 enable / +0x24 write-1-to-clear
//       +0x28 length of the packet received   +0x30 read data, +0x38 write data, 16 bits at a time (0x33ad6, 0x33b7a)
//   0x1008 status (write 1 to clear) / 0x100C enable: bit 13 bus power changed, bits 16+n DMA of endpoint n ended
//           (interrupt handler 0x33776)
//   0x1010  bit 5 start the clock, bit 4 clock running (0x33320, 0x33342)
//   0x1018  one bit per endpoint, set by the driver when a DMA transfer ends on a full packet (stored only)
//   0x1100 + 0x10*n  DMA of endpoint n (set up at 0x3352c, result worked out at 0x33660):
//       +0 bit 0 running, bit 1 towards memory (host to device), bits 16-23 packets still to go
//       +4 bits 0-10 packet size, bits 16-26 size of the last packet   +8 memory address (whole words)
//       +C the one to three bytes of a received packet that do not fill a word
//       The endpoint's +0x0C must have bit 0 set for DMA to run (0x3411a, 0x344c4).
//
// Interrupt lines: 27 for 0x0030/0x0034, 26 for 0x1008.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

namespace console {

struct DrhUsbf {
    enum : int { kNak = -1, kStall = -2 };
    static constexpr int kEps = 14;
    struct Ep {
        uint32_t r[16] = {};                 // registers as written, by offset / 4
        uint32_t events = 0, enable = 0;
        std::vector<uint8_t> tx, rx;         // being filled by the firmware / waiting for the firmware
        std::vector<uint8_t> out;            // tx packet committed, waiting for the host
        bool outReady = false, stalled = false;
        size_t rxPos = 0;
        bool rxHeld = false;                 // a received packet has not been read out yet
    } ep[kEps];
    uint32_t control = 0, status = 0, address = 0, busEvents = 0, busEnable = 0, epEnable = 0;
    uint32_t setup[4] = {};
    uint32_t sysStatus = 0, sysEnable = 0, sysCtl = 0;
    uint32_t dma[kEps][4] = {};
    uint32_t dmaFull = 0;                    // 0x1018
    std::function<uint8_t*(uint32_t, uint32_t)> mem;   // the chip's RAM
    bool trace = false;
    uint32_t fifoShown = 0;                  // for trace lines: the first data writes are shown
    uint32_t fullShown = 0, reportsShown = 0; uint8_t lastReport[128] = {};
    uint32_t inAsked = 0;                    // for trace lines: endpoints the host has asked for data
    uint32_t pc = 0;                         // for trace lines

    bool PullUp() const { return (control & 4u) && !(control & 8u); }
    // Bitmask of endpoints that can immediately answer a host IN token (ready packet, DMA, or stall).
    uint32_t InActiveMask() const {
        uint32_t m = 0;
        for (int n = 0; n < kEps; n++) {
            const Ep& e = ep[n];
            if (e.stalled || ((n == 0 || (e.r[0] & 1u)) && (e.outReady || (n && DmaOn(n, false)))))
                m |= 1u << n;
        }
        return m;
    }
    uint32_t EpSummary() const { uint32_t m = 0; for (int n = 0; n < kEps; n++) if (ep[n].events & ep[n].enable) m |= 1u << n; return m; }
    bool Line27() const { return (busEvents & busEnable) || (EpSummary() & epEnable); }
    bool Line26() const { return (sysStatus & sysEnable) != 0; }
    bool edge = false;                       // a status was cleared: the lines show a new edge if still asserted

    void Reset() { auto m = mem; *this = DrhUsbf(); mem = m; }
    // (An isochronous endpoint's transfers are started without the write to +0x0C: the driver leaves it out
    // when the transfer's flag bit 2 is set, 0x34100 and 0x341d0. ASSUMPTION: the type field at bits 2-3 of
    // +0x00 is the USB standard's, 1 = isochronous.)
    bool DmaOn(int n, bool toMemory) const { return (dma[n][0] & 1u) && bool(dma[n][0] & 2u) == toMemory && ((ep[n].r[0x0C / 4] & 1u) || ((ep[n].r[0] >> 2) & 3u) == 1u); }
    void DmaEnd(int n) { dma[n][0] &= ~1u; sysStatus |= 1u << (16 + n); }

    // ---------------- host side ----------------
    void SetBusPower(bool on) {
        const uint32_t was = status;
        status = on ? (status | 1u) : (status & ~1u);
        if (was != status) sysStatus |= 1u << 13;
    }
    // The bus goes idle or comes back (status bit 2; events: bit 2 suspend, bit 1 resume).
    void Suspend(bool on) {
        if (bool(status & 4u) == on) return;
        status = on ? (status | 4u) : (status & ~4u);
        busEvents |= on ? 4u : 2u;
        if (trace) std::printf("[DRH-USB] host: bus %s\n", on ? "idle for 3 ms: suspended" : "active again: resumed");
    }
    void BusReset() {
        status &= ~4u;
        for (auto& e : ep) { e.outReady = false; e.tx.clear(); e.rx.clear(); e.rxHeld = false; e.stalled = false; }
        status |= 0x40u;                     // the console's port is high speed
        busEvents |= 0x48u;                  // bus reset, speed known
    }
    void Setup(const uint8_t s[8]) {
        for (int i = 0; i < 4; i++) setup[i] = uint32_t(s[2 * i]) | uint32_t(s[2 * i + 1]) << 8;
        Ep& e = ep[0];
        e.outReady = false; e.tx.clear(); e.rx.clear(); e.rxHeld = false; e.stalled = false;
        e.events |= 1u;
        if (trace) std::printf("[DRH-USB] host: SETUP %02x %02x %04x %04x %04x\n", s[0], s[1], setup[1], setup[2], setup[3]);
    }
    int In(int n, uint8_t* buf, int maxLen) {
        Ep& e = ep[n];
        if (trace && !(inAsked & (1u << n))) { inAsked |= 1u << n; std::printf("[DRH-USB] host: first IN asked of ep%d (ready %d, DMA %d, control %x)\n", n, int(e.outReady), int(n && DmaOn(n, false)), e.r[0]); }
        if (e.stalled) return kStall;
        if (n && !(e.r[0] & 1u)) return kNak;
        if (n && DmaOn(n, false)) {          // straight from memory
            const uint32_t left = (dma[n][0] >> 16) & 0xFFu, size = dma[n][1] & 0x7FFu, last = (dma[n][1] >> 16) & 0x7FFu;
            const uint32_t len = left <= 1 ? last : size;
            const uint8_t* p = mem(dma[n][2], len ? len : 1);
            if (!p || int(len) > maxLen) { std::printf("[DRH-USB] ep%d: DMA to host cannot run (%u bytes at %08x)\n", n, len, dma[n][2]); return kNak; }
            std::memcpy(buf, p, len);
            dma[n][2] += len;
            dma[n][0] = (dma[n][0] & ~0x00FF0000u) | ((left ? left - 1 : 0) << 16);
            if (left <= 1) DmaEnd(n);
            if (trace) std::printf("[DRH-USB] host: IN ep%d took %u bytes (DMA)\n", n, len);
            return int(len);
        }
        if (!e.outReady) return kNak;
        const int len = int(e.out.size()) < maxLen ? int(e.out.size()) : maxLen;
        if (len) std::memcpy(buf, e.out.data(), size_t(len));
        e.outReady = false;
        OnSent(n);
        if (trace && len == 128) {             // an input report: shown when anything but its counter and its last byte changes
            if (std::memcmp(lastReport + 2, buf + 2, 125) != 0 && reportsShown++ < 400u) {
                std::printf("[DRH-USB] ep%d report:", n);
                for (int i = 0; i < 128; i++) std::printf(" %02x", buf[i]);
                std::printf("\n");
            }
            std::memcpy(lastReport, buf, 128);
        } else if (trace) std::printf("[DRH-USB] host: IN ep%d took %d bytes\n", n, len);
        return len;
    }
    int Out(int n, const uint8_t* buf, int len) {
        Ep& e = ep[n];
        if (e.stalled) return kStall;
        if (n == 0 && (e.r[0x10 / 4] & 0x80u)) return kNak;   // the firmware clears this bit when it expects the host to send (0x33c8a, 0x33c9a)
        if (n && !(e.r[0] & 1u)) return kNak;
        if (n && DmaOn(n, true)) {           // straight to memory
            const uint32_t left = (dma[n][0] >> 16) & 0xFFu, size = dma[n][1] & 0x7FFu, whole = uint32_t(len) & ~3u;
            uint8_t* p = mem(dma[n][2], whole ? whole : 4);
            if (!p) { std::printf("[DRH-USB] ep%d: DMA from host cannot run (%d bytes at %08x)\n", n, len, dma[n][2]); return kNak; }
            std::memcpy(p, buf, whole);
            dma[n][2] += whole;
            dma[n][0] = (dma[n][0] & ~0x00FF0000u) | ((left ? left - 1 : 0) << 16);
            if (trace) std::printf("[DRH-USB] host: OUT ep%d gave %d bytes (DMA)\n", n, len);
            if (left <= 1 || uint32_t(len) < size) {
                dma[n][1] = (dma[n][1] & 0x7FFu) | (uint32_t(len) << 16);
                dma[n][3] = 0;
                for (uint32_t i = whole; i < uint32_t(len); i++) dma[n][3] |= uint32_t(buf[i]) << (8 * (i - whole));
                e.r[0x28 / 4] = uint32_t(len);
                if (uint32_t(len) < size) e.events |= 0x8000u;       // short packet (the driver checks this bit at 0x33f46)
                DmaEnd(n);
            }
            return len;
        }
        // An endpoint using DMA must NAK the host between DMA transfers until the firmware re-arms it;
        // falling through to the PIO buffer would acknowledge and silently drop the OUT packet.
        if (n && ((e.r[0x0C / 4] & 1u) || ((e.r[0] >> 2) & 3u) == 1u || (sysStatus & (1u << (16 + n))))) return kNak;
        if (e.rxHeld) return kNak;
        e.rx.assign(buf, buf + len); e.rxPos = 0; e.rxHeld = true;
        e.r[0x28 / 4] = uint32_t(len);
        OnReceived(n);
        if (trace) std::printf("[DRH-USB] host: OUT ep%d gave %d bytes\n", n, len);
        return len;
    }
    void OnSent(int n);
    void OnReceived(int n);

    // ---------------- firmware side ----------------
    uint32_t Read(uint32_t o) {
        uint32_t v = 0;
        if (o >= 0x1000) {
            if (o == 0x1008) v = sysStatus;
            else if (o == 0x100C) v = sysEnable;
            else if (o == 0x1010) v = sysCtl;
            else if (o == 0x1018) v = dmaFull;
            else if (o >= 0x1100 && o < 0x1100 + 0x10 * kEps) v = dma[(o - 0x1100) / 0x10][(o & 0xC) / 4];
            else if (trace) std::printf("[DRH-USB] read of unknown %04x  pc %x\n", o, pc);
            return v;
        }
        switch (o) {
        case 0x08: return control;
        case 0x0C: return status;
        case 0x14: return address;
        case 0x20: case 0x24: case 0x28: case 0x2C: return setup[(o - 0x20) / 4];
        case 0x30: return busEvents;
        case 0x34: return EpSummary();
        case 0x38: return busEnable;
        case 0x3C: return epEnable;
        default: break;
        }
        if (o >= 0x40 && o < 0x40 + 0x40 * kEps) {
            const int n = int((o - 0x40) / 0x40); const uint32_t f = o & 0x3Cu;
            Ep& e = ep[n];
            switch (f) {
            case 0x18: return (e.outReady ? 1u : 0u) | (e.stalled ? 8u : 0u);
            case 0x1C: return e.events;
            case 0x20: return e.enable;
            case 0x30: {
                for (int i = 0; i < 2; i++) if (e.rxPos < e.rx.size()) v |= uint32_t(e.rx[e.rxPos++]) << (8 * i);
                if (e.rxPos >= e.rx.size()) e.rxHeld = false;
                return v;
            }
            default: return e.r[f / 4];
            }
        }
        if (trace) std::printf("[DRH-USB] read of unknown %04x  pc %x\n", o, pc);
        return 0;
    }
    void Write(uint32_t o, uint32_t v) {
        if (trace && o != 0x78 && (!(o >= 0x80 && (o & 0x3C) == 0x38) || fifoShown++ < 300u)) std::printf("[DRH-USB] w %04x <- %x  pc %x\n", o, v, pc);
        if (o >= 0x1000) {
            if (o == 0x1008) { sysStatus &= ~v; edge = true; }
            else if (o == 0x100C) sysEnable = v;
            else if (o == 0x1018) dmaFull = v;
            else if (o == 0x1010) { sysCtl = (v & ~0x10u) | ((v & 0x20u) ? 0x10u : (sysCtl & 0x10u)); }   // clock runs once started
            else if (o >= 0x1100 && o < 0x1100 + 0x10 * kEps) { dma[(o - 0x1100) / 0x10][(o & 0xC) / 4] = v; }
            return;
        }
        switch (o) {
        case 0x08: control = v; return;
        case 0x14: address = v; return;
        case 0x38: busEnable = v; return;
        case 0x3C: epEnable = v; return;
        case 0x40: busEvents &= ~v; edge = true; return;
        default: break;
        }
        if (o >= 0x40 && o < 0x40 + 0x40 * kEps) {
            const int n = int((o - 0x40) / 0x40); const uint32_t f = o & 0x3Cu;
            Ep& e = ep[n];
            switch (f) {
            case 0x00:
                e.r[0] = v;
                // Disabling an endpoint (0x33d9e / 0x3489e) aborts any armed DMA and buffered data so a
                // re-enabled endpoint (e.g. camera ISO EP 9 on alt 1 -> 0 -> 1) does not serve a stale packet
                // or raise a spurious DMA-done interrupt before the firmware starts the next transfer.
                if (n && !(v & 1u)) {
                    dma[n][0] &= ~1u;
                    sysStatus &= ~(1u << (16 + n));
                    e.tx.clear(); e.outReady = false;
                    e.rx.clear(); e.rxHeld = false;
                }
                return;
            case 0x14:
                if (v & 0x08u) e.stalled = true;
                if (v & 0x10u) e.stalled = false;
                if (v & 0x03u) {
                    e.tx.clear(); e.outReady = false;
                    if (v & 2u) {
                        e.rx.clear(); e.rxHeld = false;
                        // Flushing the endpoint buffer on transfer cancel (0x33df2) also stops its active DMA;
                        // the firmware's ISO cancel path (0x34784 -> 0x33dbc) does not call dma_stop separately.
                        if (n) { dma[n][0] &= ~1u; sysStatus &= ~(1u << (16 + n)); }
                    }
                }
                if (v & 0x80u) {
                    if ((v & 0x20u) && !e.tx.empty()) e.tx.pop_back();
                    e.out.swap(e.tx); e.tx.clear(); e.outReady = true;
                    if (trace) std::printf("[DRH-USB] ep%d: %zu bytes ready for the host\n", n, e.out.size());
                }
                e.r[f / 4] = v & ~0xBBu;
                return;
            case 0x20: e.enable = v; return;
            case 0x24: e.events &= ~v; edge = true; return;
            case 0x38:
                e.tx.push_back(uint8_t(v)); e.tx.push_back(uint8_t(v >> 8));
                // A packet of the endpoint's full size goes without the "packet ends" bit: the send routine sets
                // 0x80 at +0x14 only for a short one (0x3430e-0x34324), and +0x04 holds the size (128 for the
                // GamePad input endpoint, whose reports are written as 64 words and nothing else).
                // ASSUMPTION: a full packet the host has not taken yet is replaced by the next one.
                if (n && e.r[0x04 / 4] && e.tx.size() >= e.r[0x04 / 4]) {
                    e.out.swap(e.tx); e.tx.clear(); e.outReady = true;
                    if (trace && fullShown++ < 20u) std::printf("[DRH-USB] ep%d: %zu bytes ready for the host (full packet)\n", n, e.out.size());
                }
                return;
            default: e.r[f / 4] = v; return;
            }
        }
    }
};
// Endpoint events. Control pipe, from which events the firmware enables at each step (0x33c6e-0x33cc2):
// bit 0 SETUP arrived, bit 4 a data packet was taken by the host (enabled as 0x11 while it sends data),
// bit 2 the status stage finished (enabled as 0x05 after it arms the empty reply).
inline void DrhUsbf::OnSent(int n) {
    Ep& e = ep[n];
    if (n == 0) e.events |= (setup[0] & 0x80u) ? 0x10u : 0x04u;
    else e.events |= 0x01u;
}
inline void DrhUsbf::OnReceived(int n) {
    Ep& e = ep[n];
    if (n == 0) {
        if (setup[0] & 0x80u) { e.events |= 0x04u; e.rxHeld = false; }   // the empty packet that ends a read
        else e.events |= 0x40u;                                           // GUESS: data for the firmware
    } else e.events |= 0x10u;
}

} // namespace console
