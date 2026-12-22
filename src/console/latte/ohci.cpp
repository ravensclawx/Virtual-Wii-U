#include "console/latte/ohci.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace console {

namespace {
enum : uint32_t {
    CTRL_PLE = 0x04, CTRL_IE = 0x08, CTRL_CLE = 0x10, CTRL_BLE = 0x20, CTRL_HCFS = 0xC0, HCFS_OPERATIONAL = 0x80, HCFS_SUSPEND = 0xC0,
    CMD_HCR = 1, CMD_CLF = 2, CMD_BLF = 4, CMD_OCR = 8,
    INT_SO = 1, INT_WDH = 2, INT_SF = 4, INT_RD = 8, INT_UE = 0x10, INT_FNO = 0x20, INT_RHSC = 0x40, INT_MIE = 0x80000000u,
    PORT_CCS = 1, PORT_PES = 2, PORT_PSS = 4, PORT_PRS = 0x10, PORT_PPS = 0x100, PORT_LSDA = 0x200,
    PORT_CSC = 0x10000, PORT_PESC = 0x20000, PORT_PSSC = 0x40000, PORT_OCIC = 0x80000, PORT_PRSC = 0x100000,
    ED_SKIP = 0x4000, ED_ISO = 0x8000,
    CC_STALL = 4, CC_NO_RESPONSE = 5, CC_UNDERRUN = 9,
};
} // namespace

uint32_t Ohci::Rd(uint32_t addr) {
    const uint8_t* p = mem ? mem(addr, 4) : nullptr;
    if (!p) return 0;
    return littleEndian_ ? uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24))
                         : uint32_t((uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
}
void Ohci::Wr(uint32_t addr, uint32_t v) {
    uint8_t* p = mem ? mem(addr, 4) : nullptr;
    if (!p) return;
    if (littleEndian_) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }
    else { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
}
void Ohci::Wr16(uint32_t addr, uint16_t v) {
    uint8_t* p = mem ? mem(addr, 2) : nullptr;
    if (!p) return;
    if (littleEndian_) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
    else { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
}

// The schedule structures are little-endian on a standard controller; the Latte's could be either. Every
// pointer the driver stores (interrupt table entries, list heads' links) lies in the same part of memory
// as the communications area itself, which only one of the two readings will show.
void Ohci::DetectEndian() {
    if (endianKnown_ || !hcca_) return;
    int le = 0, be = 0;
    auto look = [&](uint32_t addr) {
        const uint8_t* p = mem ? mem(addr, 4) : nullptr;
        if (!p || !(p[0] | p[1] | p[2] | p[3])) return;
        const uint32_t l = uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24));
        const uint32_t b = uint32_t((uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]);
        auto plausible = [&](uint32_t v) { return (v & 0xFu) == 0 && (v >> 24) == (hcca_ >> 24); };
        if (plausible(l) && !plausible(b)) le++;
        if (plausible(b) && !plausible(l)) be++;
    };
    for (uint32_t i = 0; i < 32; i++) look(hcca_ + 4 * i);
    if (controlHead_) { look(controlHead_ + 4); look(controlHead_ + 12); }
    if (bulkHead_) { look(bulkHead_ + 4); look(bulkHead_ + 12); }
    if (le == be) return; // nothing built yet, or ambiguous: look again later
    littleEndian_ = le > be;
    endianKnown_ = true;
    std::printf("[USB] %s: schedule structures are %s-endian\n", name, littleEndian_ ? "little" : "big");
}

UsbDevice* Ohci::Find(uint32_t address) {
    for (int i = 0; i < kPorts; i++)
        if (dev_[i] && (port_[i] & PORT_PES) && dev_[i]->address == address) return dev_[i];
    return nullptr;
}

void Ohci::Attach(int port, UsbDevice* dev) {
    if (port < 0 || port >= kPorts) return;
    dev_[port] = dev;
    if (dev) { dev->trace = trace; dev->BusReset(); port_[port] |= PORT_CCS | PORT_CSC; }
    else port_[port] = (port_[port] & ~(PORT_CCS | PORT_PES)) | PORT_CSC;
    intStatus_ |= INT_RHSC;
}

void Ohci::HardwareReset() {
    for (auto& port : port_) port = 0;
    Reset();
    control_ = 0;
    tickAccum_ = 0;
    rhA_ = kPowerGoodUnits << 24;
    rhB_ = rhStatus_ = 0;
    littleEndian_ = true;
    endianKnown_ = false;
}

void Ohci::Reset() {
    control_ = HCFS_SUSPEND; // a software reset leaves the controller suspended
    cmdStatus_ = 0; intStatus_ = 0; intEnable_ = 0; hcca_ = 0;
    periodCur_ = controlHead_ = controlCur_ = bulkHead_ = bulkCur_ = doneHead_ = 0;
    fmInterval_ = 0x2EDF; fmNumber_ = 0; periodicStart_ = 0; lsThreshold_ = 0x628;
    doneCounter_ = 7;
    for (int i = 0; i < kPorts; i++) {
        port_[i] = (port_[i] & PORT_PPS) | (dev_[i] ? (PORT_CCS | PORT_CSC) : 0);
        if (dev_[i]) dev_[i]->BusReset();
    }
}

uint32_t Ohci::Read32(uint32_t off) {
    switch (off) {
    case 0x00: return 0x00000010u; // HcRevision 1.0
    case 0x04: return control_;
    case 0x08: return cmdStatus_;
    case 0x0C: return intStatus_;
    case 0x10: case 0x14: return intEnable_;
    case 0x18: return hcca_;
    case 0x1C: return periodCur_;
    case 0x20: return controlHead_;
    case 0x24: return controlCur_;
    case 0x28: return bulkHead_;
    case 0x2C: return bulkCur_;
    case 0x30: return doneHead_;
    case 0x34: return fmInterval_;
    case 0x38: return (fmInterval_ & 0x80000000u) | ((fmInterval_ & 0x3FFFu) - (tickAccum_ * (fmInterval_ & 0x3FFFu)) / 1898u);
    case 0x3C: return fmNumber_ & 0xFFFFu;
    case 0x40: return periodicStart_;
    case 0x44: return lsThreshold_;
    case 0x48: return (rhA_ & 0xFF001B00u) | uint32_t(kPorts);
    case 0x4C: return rhB_;
    case 0x50: return rhStatus_ & 0x00008000u;
    default:
        if (off >= 0x54 && off < 0x54 + 4u * kPorts) return port_[(off - 0x54) / 4];
        return 0;
    }
}

void Ohci::Write32(uint32_t off, uint32_t val) {
    switch (off) {
    case 0x04:
        if (trace && ((control_ ^ val) & CTRL_HCFS)) std::printf("[USB] %s: functional state %u -> %u\n", name, (control_ >> 6) & 3u, (val >> 6) & 3u);
        if ((val & CTRL_HCFS) == HCFS_OPERATIONAL && (control_ & CTRL_HCFS) != HCFS_OPERATIONAL)
            for (int i = 0; i < kPorts; i++) if (port_[i] & PORT_CSC) intStatus_ |= INT_RHSC;
        control_ = val & 0x7FFu;
        return;
    case 0x08:
        if (val & CMD_HCR) { Reset(); return; }
        cmdStatus_ |= val & (CMD_CLF | CMD_BLF);
        return;
    case 0x0C: intStatus_ &= ~val; return;
    case 0x10: intEnable_ |= val; return;
    case 0x14: intEnable_ &= ~val; return;
    case 0x18: hcca_ = val & ~0xFFu; return;
    case 0x20: controlHead_ = val & ~0xFu; return;
    case 0x24: controlCur_ = val & ~0xFu; return;
    case 0x28: bulkHead_ = val & ~0xFu; return;
    case 0x2C: bulkCur_ = val & ~0xFu; return;
    case 0x34: fmInterval_ = val; return;
    case 0x40: periodicStart_ = val & 0x3FFFu; return;
    case 0x44: lsThreshold_ = val & 0xFFFu; return;
    case 0x48: rhA_ = val; return;
    case 0x4C: rhB_ = val; return;
    case 0x50:
        if (val & 0x00010000u) for (int i = 0; i < kPorts; i++) {                         // set global power
            port_[i] |= PORT_PPS;
            if (dev_[i]) { port_[i] |= PORT_CCS | PORT_CSC; intStatus_ |= INT_RHSC; }   // a powered port notices its device
        }
        if (val & 0x00000001u) for (int i = 0; i < kPorts; i++) port_[i] &= ~uint32_t(PORT_PPS);
        rhStatus_ = (rhStatus_ & ~0x8000u) | ((val & 0x8000u) ? 0x8000u : 0u);
        if (val & 0x80000000u) rhStatus_ &= ~0x8000u;
        return;
    default: break;
    }
    if (off >= 0x54 && off < 0x54 + 4u * kPorts) {
        const int i = int((off - 0x54) / 4);
        uint32_t p = port_[i];
        p &= ~(val & (PORT_CSC | PORT_PESC | PORT_PSSC | PORT_OCIC | PORT_PRSC)); // write 1 to clear
        if (val & 0x001) p &= ~uint32_t(PORT_PES);                               // clear port enable
        if ((val & 0x002) && (p & PORT_CCS)) p |= PORT_PES;                       // set port enable
        if ((val & 0x004) && (p & PORT_CCS)) p |= PORT_PSS;                       // suspend
        if ((val & 0x008) && (p & PORT_PSS)) p = (p & ~uint32_t(PORT_PSS)) | PORT_PSSC; // resume
        if (val & 0x100) { p |= PORT_PPS; if (dev_[i]) { p |= PORT_CCS | PORT_CSC; intStatus_ |= INT_RHSC; } }
        if (val & 0x200) p &= ~uint32_t(PORT_PPS);
        if ((val & 0x010) && (p & PORT_CCS)) {                                    // port reset: completes at once
            if (dev_[i]) dev_[i]->BusReset();
            p = (p & ~uint32_t(PORT_PRS | PORT_PSS)) | PORT_PES | PORT_PRSC;
            intStatus_ |= INT_RHSC;
            if (trace) std::printf("[USB] %s: port %d reset, device enabled\n", name, i);
        }
        port_[i] = p;
        return;
    }
}

// Copies between a transfer's buffer and host memory. The buffer runs from cbp to be and may span two
// pages that need not be adjacent: the first page is cbp's, the second is be's.
bool Ohci::CopyBuf(uint32_t cbp, uint32_t be, uint32_t pos, uint8_t* data, uint32_t n, bool toGuest) {
    const uint32_t firstLen = ((cbp ^ be) & ~0xFFFu) ? 0x1000u - (cbp & 0xFFFu) : (be - cbp + 1u);
    while (n) {
        uint32_t addr, room;
        if (pos < firstLen) { addr = cbp + pos; room = firstLen - pos; }
        else { addr = (be & ~0xFFFu) + (pos - firstLen); room = (be & 0xFFFu) + 1u - (pos - firstLen); if (int32_t(room) <= 0) return false; }
        const uint32_t chunk = n < room ? n : room;
        uint8_t* p = mem ? mem(addr, chunk) : nullptr;
        if (!p) return false;
        if (toGuest) std::memcpy(p, data, chunk); else std::memcpy(data, p, chunk);
        data += chunk; pos += chunk; n -= chunk;
    }
    return true;
}

// Runs the transfers queued on one endpoint. Returns true when at least one was retired.
bool Ohci::ServiceEd(uint32_t ed) {
    bool any = false;
    for (int guard = 0; guard < 16; guard++) {
        const uint32_t info = Rd(ed), tail = Rd(ed + 4) & ~0xFu, headRaw = Rd(ed + 8);
        const uint32_t head = headRaw & ~0xFu;
        if ((info & (ED_SKIP | ED_ISO)) || (headRaw & 1u) || head == tail || !head) return any;
        const uint32_t address = info & 0x7Fu, ep = (info >> 7) & 0xFu, maxPacket = (info >> 16) & 0x7FFu;
        const uint32_t td = head, tdInfo = Rd(td), cbp = Rd(td + 4), next = Rd(td + 8), be = Rd(td + 12);
        uint32_t dir = (info >> 11) & 3u;              // 1 OUT, 2 IN, otherwise taken from the transfer
        const uint32_t dp = (tdInfo >> 19) & 3u;       // 0 SETUP, 1 OUT, 2 IN
        if (dir != 1u && dir != 2u) dir = dp;
        const uint32_t total = cbp ? (((cbp ^ be) & ~0xFFFu) ? (0x1000u - (cbp & 0xFFFu)) + (be & 0xFFFu) + 1u : be - cbp + 1u) : 0u;

        UsbDevice* dev = Find(address);
        std::vector<uint8_t> data(total ? total : 1);
        int done = 0;
        uint32_t cc = 0;
        if (!dev) cc = CC_NO_RESPONSE;
        else if (dir == 0) {                           // SETUP
            if (total < 8 || !CopyBuf(cbp, be, 0, data.data(), 8, false)) cc = CC_NO_RESPONSE;
            else { dev->Setup(data.data()); done = int(total); }
        } else if (dir == 1) {                         // OUT
            if (total && !CopyBuf(cbp, be, 0, data.data(), total, false)) cc = CC_NO_RESPONSE;
            else done = ep == 0 ? dev->ControlOut(data.data(), int(total)) : dev->Out(int(ep), data.data(), int(total));
        } else {                                       // IN
            done = ep == 0 ? dev->ControlIn(data.data(), int(total)) : dev->In(int(ep | 0x80u), data.data(), int(total));
            if (done > 0 && !CopyBuf(cbp, be, 0, data.data(), uint32_t(done), true)) cc = CC_NO_RESPONSE;
        }
        if (!cc && done == UsbDevice::kNak) return any; // stays queued; tried again next frame
        if (!cc && done == UsbDevice::kStall) cc = CC_STALL;
        if (cc) done = 0;

        uint32_t newCbp = 0;
        if (!cc && uint32_t(done) < total) {            // short packet
            newCbp = cbp + uint32_t(done);
            if (((cbp ^ be) & ~0xFFFu) && uint32_t(done) >= 0x1000u - (cbp & 0xFFFu))
                newCbp = (be & ~0xFFFu) + (uint32_t(done) - (0x1000u - (cbp & 0xFFFu)));
            if (!(tdInfo & 0x00040000u)) cc = CC_UNDERRUN; // buffer rounding not allowed for this transfer
        }
        // Data toggle: one flip per packet moved; carried in the endpoint between transfers.
        const uint32_t packets = done > 0 ? (uint32_t(done) + (maxPacket ? maxPacket : 8u) - 1u) / (maxPacket ? maxPacket : 8u) : 1u;
        uint32_t toggle = (tdInfo & 0x02000000u) ? ((tdInfo >> 24) & 1u) : ((headRaw >> 1) & 1u);
        if (!cc || cc == CC_UNDERRUN) toggle ^= packets & 1u;

        // Retire: onto the done queue, and the endpoint moves to the next transfer (or halts on an error).
        Wr(td, (tdInfo & 0x00FFFFFFu) | (toggle << 24) | 0x02000000u | (cc << 28));
        Wr(td + 4, newCbp);
        Wr(td + 8, doneHead_);
        doneHead_ = td;
        Wr(ed + 8, (next & ~0xFu) | (toggle << 1) | (cc ? 1u : 0u));
        const uint32_t di = (tdInfo >> 21) & 7u;
        if (di < doneCounter_) doneCounter_ = di;
        if (cc) doneCounter_ = 0;
        any = true;
        if (trace && traceN_ < 400u && (cc || ep == 0)) {
            traceN_++;
            std::printf("[USB] %s: addr %u ep %u %s %u/%u bytes%s\n", name, address, ep, dir == 0 ? "SETUP" : dir == 1 ? "OUT" : "IN", unsigned(done), total,
                        cc == 0 ? "" : cc == CC_STALL ? "  STALL" : cc == CC_UNDERRUN ? "  short" : "  no response");
        }
        if (cc) return any;
    }
    return any;
}

void Ohci::RunList(uint32_t ed, int limit) {
    for (int i = 0; i < limit && ed; i++) {
        ServiceEd(ed);
        ed = Rd(ed + 12) & ~0xFu;
    }
}

void Ohci::FrameEnd() {
    fmNumber_ = (fmNumber_ + 1u) & 0xFFFFu;
    for (UsbDevice* d : dev_) if (d) d->Frame();
    if (!hcca_) return;
    Wr16(hcca_ + 0x80, uint16_t(fmNumber_));
    Wr16(hcca_ + 0x82, 0);
    if (fmNumber_ == 0 || fmNumber_ == 0x8000u) intStatus_ |= INT_FNO;
    intStatus_ |= INT_SF;
    // Hand the retired transfers to the driver once it has taken the previous batch.
    if (doneCounter_ == 0 && doneHead_ && !(intStatus_ & INT_WDH)) {
        Wr(hcca_ + 0x84, doneHead_ | ((intStatus_ & intEnable_ & ~uint32_t(INT_WDH) & 0x7FFFFFFFu) ? 1u : 0u));
        doneHead_ = 0;
        doneCounter_ = 7;
        intStatus_ |= INT_WDH;
    } else if (doneCounter_ != 7 && doneCounter_ != 0) doneCounter_--;
}

bool Ohci::Tick(uint32_t cycles) {
    if ((control_ & CTRL_HCFS) == HCFS_OPERATIONAL) {
        tickAccum_ += cycles;
        int frames = 0;
        while (tickAccum_ >= 1898u && frames++ < 4) { // one frame (1 ms)
            tickAccum_ -= 1898u;
            DetectEndian();
            if (endianKnown_) {
                if ((control_ & CTRL_PLE) && hcca_) RunList(Rd(hcca_ + 4u * (fmNumber_ & 31u)) & ~0xFu, 64);
                if (control_ & CTRL_CLE) { RunList(controlHead_, 64); cmdStatus_ &= ~uint32_t(CMD_CLF); }
                if (control_ & CTRL_BLE) { RunList(bulkHead_, 64); cmdStatus_ &= ~uint32_t(CMD_BLF); }
            }
            FrameEnd();
        }
        if (tickAccum_ >= 1898u) tickAccum_ %= 1898u;
    }
    return (intEnable_ & INT_MIE) && (intStatus_ & intEnable_ & 0x7FFFFFFFu) != 0;
}

} // namespace console
