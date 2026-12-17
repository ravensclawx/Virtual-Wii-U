#include <algorithm>
#include "console/latte/ehci.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace console {

namespace {
enum : uint32_t {
    CMD_RUN = 1, CMD_RESET = 2, CMD_PSE = 0x10, CMD_ASE = 0x20, CMD_IAAD = 0x40,
    STS_INT = 1, STS_ERR = 2, STS_PCD = 4, STS_FLR = 8, STS_IAA = 0x20, STS_HALTED = 0x1000, STS_PSS = 0x4000, STS_ASS = 0x8000,
    PORT_CCS = 1, PORT_CSC = 2, PORT_PE = 4, PORT_PEC = 8, PORT_OCC = 0x20, PORT_SUSPEND = 0x80, PORT_RESET = 0x100, PORT_POWER = 0x1000, PORT_OWNER = 0x2000,
    TOK_ACTIVE = 0x80, TOK_HALTED = 0x40, TOK_XACTERR = 0x08,
};
} // namespace

uint32_t Ehci::Rd(uint32_t addr) {
    const uint8_t* p = mem ? mem(addr, 4) : nullptr;
    if (!p) return 1u; // reads as a terminated link
    return littleEndian_ ? uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24))
                         : uint32_t((uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
}
void Ehci::Wr(uint32_t addr, uint32_t v) {
    uint8_t* p = mem ? mem(addr, 4) : nullptr;
    if (!p) return;
    if (littleEndian_) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
    else { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
}

// The schedule structures are little-endian on a standard controller; the Latte's could be either. The
// head of the asynchronous list links to a queue head (type field = 1) at a 32-byte aligned address.
void Ehci::DetectEndian() {
    if (endianKnown_ || !asyncAddr_) return;
    const uint8_t* p = mem ? mem(asyncAddr_ & ~0x1Fu, 4) : nullptr;
    if (!p) return;
    const uint32_t le = uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24));
    const uint32_t be = uint32_t((uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
    auto plausible = [&](uint32_t v) { return (v & 0x1Fu) == 2u && (v >> 28) == (asyncAddr_ >> 28); };
    if (plausible(le) == plausible(be)) return; // not built yet, or ambiguous: look again later
    littleEndian_ = plausible(le);
    endianKnown_ = true;
    std::printf("[USB] %s: schedule structures are %s-endian\n", name, littleEndian_ ? "little" : "big");
}

UsbDevice* Ehci::Find(uint32_t address) {
    for (int i = 0; i < kPorts; i++)
        if (dev_[i] && (portsc_[i] & PORT_PE) && dev_[i]->address == address) return dev_[i];
    return nullptr;
}

void Ehci::Attach(int port, UsbDevice* dev) {
    if (port < 0 || port >= kPorts) return;
    dev_[port] = dev;
    idle_[port] = 0; suspended_[port] = false;
    if (dev) { dev->trace = trace; dev->BusReset(); portsc_[port] |= PORT_CCS | PORT_CSC; }
    else portsc_[port] = (portsc_[port] & ~(PORT_CCS | PORT_PE)) | PORT_CSC | PORT_PEC;
    sts_ |= STS_PCD;
}

uint32_t Ehci::Read32(uint32_t off) {
    switch (off) {
    case 0x00: return 0x01000010u;           // HCIVERSION 1.0, CAPLENGTH 0x10
    case 0x04: return 0x00001114u;           // HCSPARAMS: 4 ports, port power control, 1 companion
    case 0x08: return 0x00000006u;           // HCCPARAMS
    case 0x10: return cmd_;
    case 0x14: {
        uint32_t s = sts_ & ~(STS_HALTED | STS_PSS | STS_ASS);
        if (!(cmd_ & CMD_RUN)) s |= STS_HALTED;
        else { if (cmd_ & CMD_PSE) s |= STS_PSS; if (cmd_ & CMD_ASE) s |= STS_ASS; }
        return s;
    }
    case 0x18: return intr_;
    case 0x1C: return frindex_ & 0x3FFFu;
    case 0x24: return periodicBase_;
    case 0x28: return asyncAddr_;
    case 0x50: return configFlag_;
    default:
        if (off >= 0x54 && off < 0x54 + 4u * kPorts) return portsc_[(off - 0x54) / 4];
        return off < 0x100 ? misc_[off / 4] : 0;
    }
}

void Ehci::Write32(uint32_t off, uint32_t val) {
    switch (off) {
    case 0x10:
        if (val & CMD_RESET) { // host controller reset; attached devices stay attached
            cmd_ = 0x00080000; sts_ = 0; intr_ = 0; frindex_ = 0; periodicBase_ = 0; asyncAddr_ = 0; configFlag_ = 0;
            for (int i = 0; i < kPorts; i++) { portsc_[i] = dev_[i] ? (PORT_CCS | PORT_CSC) : 0; if (dev_[i]) dev_[i]->BusReset(); }
            return;
        }
        cmd_ = val & ~CMD_IAAD;
        if (val & CMD_IAAD) sts_ |= STS_IAA; // "tell me when removed queue heads are no longer in use": immediately
        return;
    case 0x14: sts_ &= ~(val & 0x3Fu); return;
    case 0x18: intr_ = val & 0x3Fu; return;
    case 0x1C: frindex_ = val & 0x3FFFu; return;
    case 0x24: periodicBase_ = val & ~0xFFFu; return;
    case 0x28: asyncAddr_ = val & ~0x1Fu; return;
    case 0x50: {
        const uint32_t prev = configFlag_;
        configFlag_ = val & 1u;
        if (!prev && configFlag_) {
            bool any = false;
            for (int i = 0; i < kPorts; i++) {
                if (dev_[i]) { portsc_[i] |= PORT_CCS | PORT_CSC; any = true; }
            }
            if (any) sts_ |= STS_PCD;
        }
        return;
    }
    default: break;
    }
    if (off >= 0x54 && off < 0x54 + 4u * kPorts) {
        const int i = int((off - 0x54) / 4);
        uint32_t p = portsc_[i];
        const bool wasPowered = (p & PORT_POWER) != 0;
        p &= ~(val & (PORT_CSC | PORT_PEC | PORT_OCC));                 // write 1 to clear
        p = (p & ~(PORT_POWER | PORT_OWNER)) | (val & (PORT_POWER | PORT_OWNER));
        if (!wasPowered && (p & PORT_POWER) && dev_[i]) {
            p |= PORT_CCS | PORT_CSC;
            sts_ |= STS_PCD;
        }
        if (!(val & PORT_PE)) p &= ~PORT_PE;                             // can only be cleared by software
        if ((val & PORT_RESET) && !(p & PORT_RESET)) {
            p = (p | PORT_RESET) & ~PORT_PE;
            if (dev_[i]) dev_[i]->BusReset();
            if (trace) std::printf("[USB] %s: port %d reset\n", name, i);
        } else if (!(val & PORT_RESET) && (p & PORT_RESET)) {
            p &= ~PORT_RESET;                                            // reset done: a high-speed device is enabled
            if (dev_[i] && dev_[i]->HighSpeed()) p |= PORT_PE;
            if (trace) std::printf("[USB] %s: port %d reset complete, %s\n", name, i, (p & PORT_PE) ? "device enabled" : "no high-speed device");
        }
        portsc_[i] = p;
        return;
    }
    if (off < 0x100) misc_[off / 4] = val;
}

// Copies between a transfer's buffer pages and host memory. pos = byte offset within the transfer.
bool Ehci::CopyBuf(const uint32_t bufs[5], uint32_t pos, uint8_t* data, uint32_t n, bool toGuest) {
    const uint32_t first = bufs[0] & 0xFFFu;
    while (n) {
        const uint32_t at = first + pos, page = at >> 12, inPage = at & 0xFFFu;
        if (page > 4) return false;
        const uint32_t chunk = n < 0x1000u - inPage ? n : 0x1000u - inPage;
        uint8_t* p = mem ? mem((bufs[page] & ~0xFFFu) + inPage, chunk) : nullptr;
        if (!p) return false;
        if (toGuest) std::memcpy(p, data, chunk); else std::memcpy(data, p, chunk);
        data += chunk; pos += chunk; n -= chunk;
    }
    return true;
}

void Ehci::ProcessQh(uint32_t qh) {
    const uint32_t ch = Rd(qh + 4);
    const uint32_t address = ch & 0x7Fu, ep = (ch >> 8) & 0xFu, maxPacket = (ch >> 16) & 0x7FFu;
    const bool toggleFromTd = (ch & 0x4000u) != 0;
    for (int guard = 0; guard < 32; guard++) {
        uint32_t token = Rd(qh + 0x18);
        if (!(token & TOK_ACTIVE)) {
            if (token & TOK_HALTED) return;
            const uint32_t next = Rd(qh + 0x10);
            if (next & 1u) return;
            const uint32_t td = next & ~0x1Fu;
            const uint32_t tdToken = Rd(td + 8);
            if (!(tdToken & TOK_ACTIVE)) return;
            Wr(qh + 0x0C, td);
            Wr(qh + 0x10, Rd(td));
            Wr(qh + 0x14, Rd(td + 4));
            token = toggleFromTd ? tdToken : ((tdToken & 0x7FFFFFFFu) | (token & 0x80000000u));
            Wr(qh + 0x18, token);
            for (uint32_t i = 0; i < 5; i++) Wr(qh + 0x1C + 4 * i, Rd(td + 0x0C + 4 * i));
        }
        const uint32_t td = Rd(qh + 0x0C) & ~0x1Fu;
        const uint32_t pid = (token >> 8) & 3u, total = (token >> 16) & 0x7FFFu;
        uint32_t bufs[5];
        for (uint32_t i = 0; i < 5; i++) bufs[i] = Rd(qh + 0x1C + 4 * i);
        UsbDevice* dev = Find(address);
        auto finish = [&](uint32_t newToken, uint32_t status) {
            Wr(qh + 0x18, newToken);
            Wr(td + 8, newToken);
            sts_ |= status;
        };
        if (!dev) { // nobody answers: the transaction times out
            finish((token & ~uint32_t(TOK_ACTIVE)) | TOK_HALTED | TOK_XACTERR, STS_ERR);
            return;
        }
        std::vector<uint8_t> data(total ? total : 1);
        int done = 0;
        if (pid == 2) {                                   // SETUP
            if (total < 8 || !CopyBuf(bufs, 0, data.data(), 8, false)) { finish((token & ~uint32_t(TOK_ACTIVE)) | TOK_HALTED | TOK_XACTERR, STS_ERR); return; }
            done = dev->Setup(data.data());
            if (int(total) < done) done = int(total);
        } else if (pid == 0) {                            // OUT
            if (total && !CopyBuf(bufs, 0, data.data(), total, false)) { finish((token & ~uint32_t(TOK_ACTIVE)) | TOK_HALTED | TOK_XACTERR, STS_ERR); return; }
            done = ep == 0 ? dev->ControlOut(data.data(), int(total)) : dev->Out(int(ep), data.data(), int(total));
        } else {                                          // IN
            done = ep == 0 ? dev->ControlIn(data.data(), int(total)) : dev->In(int(ep | 0x80u), data.data(), int(total));
            if (done > 0 && !CopyBuf(bufs, 0, data.data(), uint32_t(done), true)) { finish((token & ~uint32_t(TOK_ACTIVE)) | TOK_HALTED | TOK_XACTERR, STS_ERR); return; }
        }
        if (done == UsbDevice::kNak) return;              // stays active; tried again on the next pass
        if (done == UsbDevice::kStall) { finish((token & ~uint32_t(TOK_ACTIVE)) | TOK_HALTED, STS_ERR | STS_INT); return; }
        const uint32_t remaining = total - uint32_t(done);
        const uint32_t packets = done ? (uint32_t(done) + (maxPacket ? maxPacket : 64u) - 1u) / (maxPacket ? maxPacket : 64u) : 1u;
        uint32_t newToken = (token & 0x8000FF00u) | (remaining << 16); // status cleared, not active
        if (packets & 1u) newToken ^= 0x80000000u;
        const bool shortIn = pid == 1 && remaining != 0;
        finish(newToken, ((token & 0x8000u) || shortIn) ? uint32_t(STS_INT) : 0u);
        if (shortIn) { const uint32_t alt = Rd(qh + 0x14); if (!(alt & 1u)) Wr(qh + 0x10, alt); }
    }
}

void Ehci::RunAsync() {
    const uint32_t head = asyncAddr_ & ~0x1Fu;
    if (!head) return;
    uint32_t qh = head;
    for (int i = 0; i < 64; i++) {
        ProcessQh(qh);
        const uint32_t link = Rd(qh);
        if (link & 1u) break;
        qh = link & ~0x1Fu;
        if (qh == head) break;
    }
}

// An isochronous transfer descriptor: eight transactions, one for each microframe of its frame (EHCI 1.0,
// 3.3). The model steps a frame at a time, so the eight are done together. Each active one asks the device
// once; what comes (nothing, too) is written with its length, and the transaction is done either way.
void Ehci::ProcessItd(uint32_t itd) {
    const uint32_t b0 = Rd(itd + 0x24), b1 = Rd(itd + 0x28);
    const uint32_t address = b0 & 0x7Fu, ep = (b0 >> 8) & 0xFu, maxPacket = b1 & 0x7FFu, mult = Rd(itd + 0x2C) & 3u;
    const bool in = b1 & 0x800u;
    UsbDevice* dev = Find(address);
    uint8_t data[3 * 1024];
    for (uint32_t u = 0; u < 8; u++) {
        uint32_t t = Rd(itd + 4 + 4 * u);
        if (!(t & 0x80000000u)) continue;
        const uint32_t page = (t >> 12) & 7u, offset = t & 0xFFFu, room = (t >> 16) & 0xFFFu;
        uint32_t got = 0, status = 0;
        if (!dev) status = 0x10000000u;                      // transaction error: nobody answered
        else if (in) {
            const uint32_t most = std::min(std::min(room, maxPacket * (mult ? mult : 1u)), uint32_t(sizeof data));
            got = uint32_t(dev->IsoIn(int(ep | 0x80u), data, int(most)));
            for (uint32_t done = 0; done < got;) {           // the buffer may run on into the next page
                const uint32_t at = offset + done, pg = page + (at >> 12), inPage = at & 0xFFFu;
                const uint32_t chunk = std::min(got - done, 0x1000u - inPage);
                uint8_t* p = (pg <= 6 && mem) ? mem((Rd(itd + 0x24 + 4 * pg) & ~0xFFFu) + inPage, chunk) : nullptr;
                if (!p) { status = 0x40000000u; got = done; break; }
                std::memcpy(p, data + done, chunk);
                done += chunk;
            }
            if (trace && got && isoTraceN_ < 16u) { isoTraceN_++; std::printf("[USB] %s: isochronous IN, device %u endpoint %u: %u bytes\n", name, address, ep, got); }
        }
        Wr(itd + 4 + 4 * u, (t & 0x0000FFFFu) | status | ((in ? got : 0u) << 16));
        if (t & 0x8000u) sts_ |= STS_INT;
    }
}

void Ehci::RunPeriodic() {
    if (!periodicBase_) return;
    static const uint32_t kListSize[4] = { 1024u, 512u, 256u, 1024u };  // USBCMD frame list size field
    const uint32_t frames = kListSize[(cmd_ >> 2) & 3u];
    uint32_t entry = Rd(periodicBase_ + 4u * ((frindex_ >> 3) & (frames - 1u)));
    for (int i = 0; i < 32 && !(entry & 1u); i++) {
        const uint32_t addr = entry & ~0x1Fu;
        if (trace && periodicTraceN_ < 12u && addr != periodicLast_ && ((entry >> 1) & 3u) == 1u && Rd(addr + 4) != 0u) {
            periodicLast_ = addr; periodicTraceN_++;
            std::printf("[USB] %s: periodic entry %08x type %u: characteristics %08x capabilities %08x token %08x next-td %08x\n", name, addr,
                        (entry >> 1) & 3u, Rd(addr + 4), Rd(addr + 8), Rd(addr + 0x18), Rd(addr + 0x10));
        }
        if (((entry >> 1) & 3u) == 1u) ProcessQh(addr);
        else if (((entry >> 1) & 3u) == 0u) ProcessItd(addr);
        entry = Rd(addr);
    }
}

// A device hears start-of-frame packets while the controller runs and its port is enabled and not suspended.
// After 3 ms without them (and without a reset on the wire) it is suspended, as the USB 2.0 standard has it.
void Ehci::BusActivity(uint32_t cycles) {
    for (int i = 0; i < kPorts; i++) {
        if (!dev_[i]) { idle_[i] = 0; suspended_[i] = false; continue; }
        const uint32_t p = portsc_[i];
        const bool active = (p & PORT_RESET) || ((cmd_ & CMD_RUN) && (p & PORT_PE) && !(p & PORT_SUSPEND));
        if (active) {
            idle_[i] = 0;
            if (suspended_[i]) { suspended_[i] = false; dev_[i]->OnSuspend(false); }
        } else if (!suspended_[i] && (idle_[i] += cycles) >= 5695u) {   // 3 ms
            suspended_[i] = true;
            dev_[i]->OnSuspend(true);
        }
    }
}

bool Ehci::Tick(uint32_t cycles) {
    BusActivity(cycles);
    // Port reset: a real hub driver holds reset for ~50 ms and clears it itself; nothing to time here.
    if (cmd_ & CMD_RUN) {
        tickAccum_ += cycles;
        if (tickAccum_ >= 237u) { // one microframe (125 us)
            tickAccum_ %= 237u;
            DetectEndian();
            if (endianKnown_ && (cmd_ & CMD_ASE)) RunAsync();
            if (++frameAccum_ >= 8u) {
                frameAccum_ = 0;
                const uint32_t before = frindex_;
                frindex_ = (frindex_ + 8u) & 0x3FFFu;
                if (frindex_ < before) sts_ |= STS_FLR;
                if (endianKnown_ && (cmd_ & CMD_PSE)) RunPeriodic();
            }
        }
    }
    return (sts_ & intr_ & 0x3Fu) != 0;
}

} // namespace console
