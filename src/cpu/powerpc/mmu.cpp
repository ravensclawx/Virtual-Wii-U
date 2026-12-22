#include "cpu/powerpc/cpu.h"
#include "cpu/powerpc/jit.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include <cstdio>
#include <cstring>

namespace espresso {

bool EspressoCore::Translate(uint32_t ea, bool isInstr, bool isWrite, uint32_t& outPa) {
    // Software TLB in front of the BAT/HTAB walk. Valid until the mapping changes (mmuEpoch);
    // keyed by access type and privilege so protection results stay exact.
    bool translateOn = isInstr ? ((msr & MSR_IR) != 0) : ((msr & MSR_DR) != 0);
    if (!translateOn) { outPa = ea; return true; }
    uint32_t vpn = ea >> 12;
    uint32_t kind = (isInstr ? 1u : 0u) | (isWrite ? 2u : 0u) | ((msr & MSR_PR) ? 4u : 0u);
    SoftTlbEntry& t = softTlb_[kind][vpn & (kSoftTlbSize - 1u)];
    if (__builtin_expect(t.vpn == vpn && t.epoch == mmuEpoch, 1)) {
        outPa = t.ppn | (ea & 0xFFFu);
        return true;
    }
    uint32_t pa = 0;
    if (!TranslateSlow(ea, isInstr, isWrite, pa)) return false;
    if (!probeOnly) { t.vpn = vpn; t.epoch = mmuEpoch; t.ppn = pa & ~0xFFFu; }
    outPa = pa;
    return true;
}

bool EspressoCore::TranslateSlow(uint32_t ea, bool isInstr, bool isWrite, uint32_t& outPa) {
    bool translateOn = isInstr ? ((msr & MSR_IR) != 0) : ((msr & MSR_DR) != 0);
    if (!translateOn) {
        outPa = ea;
        return true;
    }

    bool supervisor = (msr & MSR_PR) == 0;
    uint32_t numBats = (hid4 & (1u << 25)) ? 8u : 4u; // HID4.SBE enables BAT4..7 on Espresso/750CL
    const uint32_t* batU = isInstr ? ibatU : dbatU;
    const uint32_t* batL = isInstr ? ibatL : dbatL;

    // 1) Check IBAT/DBAT arrays (takes priority over Segment/Page Table)
    for (uint32_t i = 0; i < numBats; i++) {
        uint32_t u = batU[i];
        bool valid = supervisor ? ((u & 2u) != 0) : ((u & 1u) != 0);
        if (!valid) continue;
        uint32_t bl = (u >> 2) & 0x7FFu;
        uint32_t mask = ~(bl << 17) & 0xFFFE0000u;
        if ((ea & mask) == (u & mask)) {
            uint32_t l = batL[i];
            uint32_t pp = l & 3u;
            if (pp == 0 || (isWrite && pp != 2u)) {
                if (!probeOnly) {
                    if (isInstr) {
                        RaiseException(EXC_ISI, 0x08000000u);
                    } else {
                        dar = ea;
                        dsisr = 0x08000000u | (isWrite ? 0x02000000u : 0u);
                        RaiseException(EXC_DSI);
                    }
                }
                return false;
            }
            outPa = (l & mask) | (ea & ~mask);
            return true;
        }
    }

    // 2) Segment Register + Hardware Page Table (HTAB) walk
    uint32_t seg = sr[ea >> 28];
    if (seg & 0x80000000u) {
        // Direct-store segment (T=1) not used by Cafe OS
        if (!probeOnly) {
            if (isInstr) {
                RaiseException(EXC_ISI, 0x10000000u);
            } else {
                dar = ea;
                dsisr = 0x40000000u | (isWrite ? 0x02000000u : 0u);
                RaiseException(EXC_DSI);
            }
        }
        return false;
    }

    if (isInstr && (seg & 0x10000000u)) { // No-execute segment (N=1)
        if (!probeOnly) RaiseException(EXC_ISI, 0x10000000u);
        return false;
    }

    uint32_t vsid     = seg & 0x00FFFFFFu;
    bool     largePg  = (hid4 & (1u << 24)) != 0; // Espresso HID4.LPE (bit 7 BE / 24 LE) -> 128 KiB HTAB pages!
    uint32_t pageIdx  = largePg ? ((ea >> 17) & 0x7FFu) : ((ea >> 12) & 0xFFFFu);
    uint32_t api      = (ea >> 22) & 0x3Fu;
    uint32_t htabOrg  = sdr1 & 0xFFFF0000u;
    uint32_t htabMask = sdr1 & 0x000001FFu;
    uint32_t primaryHash = (vsid & 0x7FFFFu) ^ pageIdx;

    bool key = supervisor ? ((seg & 0x40000000u) != 0) : ((seg & 0x20000000u) != 0);

    for (uint32_t h = 0; h < 2; h++) {
        uint32_t hash = h ? (~primaryHash & 0x7FFFFu) : primaryHash;
        uint32_t ptegOffset = (((hash >> 10) & htabMask) << 16) | ((hash & 0x3FFu) << 6);
        uint32_t ptegAddr = htabOrg | ptegOffset;
        uint32_t targetW0 = 0x80000000u | (vsid << 7) | (h << 6) | api;

        for (uint32_t entry = 0; entry < 8; entry++) {
            uint32_t pteAddr = ptegAddr + entry * 8u;
            uint32_t w0 = bus_.PpcRead32(pteAddr);
            if (w0 == targetW0) {
                uint32_t w1 = bus_.PpcRead32(pteAddr + 4u);
                uint32_t pp = w1 & 3u;
                // Check page protection (Key + PP)
                bool allowed = false;
                if (!key) {
                    // Key=0: PP=00/01/10 -> RW, PP=11 -> RO
                    allowed = isWrite ? (pp != 3u) : true;
                } else {
                    // Key=1: PP=00 -> none, PP=01/11 -> RO, PP=10 -> RW
                    if (pp == 2u) allowed = true;
                    else if ((pp == 1u || pp == 3u) && !isWrite) allowed = true;
                }
                if (!allowed) {
                    if (!probeOnly) {
                        if (isInstr) {
                            RaiseException(EXC_ISI, 0x08000000u);
                        } else {
                            dar = ea;
                            dsisr = 0x08000000u | (isWrite ? 0x02000000u : 0u);
                            RaiseException(EXC_DSI);
                        }
                    }
                    return false;
                }
                // Set Referenced (R=0x100) and Changed (C=0x80) bits in PTE
                if (!probeOnly) {
                    uint32_t newW1 = w1 | 0x100u | (isWrite ? 0x80u : 0u);
                    if (newW1 != w1) bus_.PpcWrite32(pteAddr + 4u, newW1);
                }
                outPa = largePg
                    ? ((w1 & 0xFFFE0000u) | (ea & 0x0001FFFFu))
                    : ((w1 & 0xFFFFF000u) | (ea & 0x00000FFFu));
                return true;
            }
        }
    }

    // Page fault (not found in HTAB)
    if (!probeOnly) {
        if (isInstr) {
            RaiseException(EXC_ISI, 0x40000000u);
        } else {
            dar = ea;
            dsisr = 0x40000000u | (isWrite ? 0x02000000u : 0u);
            RaiseException(EXC_DSI);
        }
    }
    return false;
}

static inline uint16_t loadBe16(const uint8_t* p) {
    uint16_t v; std::memcpy(&v, p, 2); return __builtin_bswap16(v);
}
static inline uint32_t loadBe32(const uint8_t* p) {
    uint32_t v; std::memcpy(&v, p, 4); return __builtin_bswap32(v);
}
static inline void storeBe16(uint8_t* p, uint16_t v) {
    v = __builtin_bswap16(v); std::memcpy(p, &v, 2);
}
static inline void storeBe32(uint8_t* p, uint32_t v) {
    v = __builtin_bswap32(v); std::memcpy(p, &v, 4);
}

bool EspressoCore::Read8(uint32_t ea, uint8_t& out) {
    uint32_t pg = ea & ~0xFFFu;
    if (__builtin_expect(pg == dreadTag && dreadHostPtr != nullptr, 1)) {
        out = dreadHostPtr[ea & 0xFFFu];
        return true;
    }
    uint32_t pa = 0;
    if (!Translate(ea, false, false, pa)) return false;
    if (const uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
        dreadTag = pg;
        dreadHostPtr = hp;
        out = hp[pa & 0xFFFu];
        return true;
    }
    out = bus_.PpcRead8(pa);
    return true;
}

bool EspressoCore::Read16(uint32_t ea, uint16_t& out) {
    uint32_t off = ea & 0xFFFu;
    if (__builtin_expect(off <= 0xFFEu, 1)) {
        uint32_t pg = ea & ~0xFFFu;
        if (__builtin_expect(pg == dreadTag && dreadHostPtr != nullptr, 1)) {
            out = loadBe16(dreadHostPtr + off);
            return true;
        }
        uint32_t pa = 0;
        if (!Translate(ea, false, false, pa)) return false;
        if (const uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
            dreadTag = pg;
            dreadHostPtr = hp;
            out = loadBe16(hp + off);
            return true;
        }
        out = bus_.PpcRead16(pa);
        return true;
    }
    uint8_t b0, b1;
    if (!Read8(ea, b0) || !Read8(ea + 1, b1)) return false;
    out = uint16_t(b0 << 8) | b1;
    return true;
}

bool EspressoCore::Read32(uint32_t ea, uint32_t& out) {
    uint32_t off = ea & 0xFFFu;
    if (__builtin_expect(off <= 0xFFCu, 1)) {
        uint32_t pg = ea & ~0xFFFu;
        if (__builtin_expect(pg == dreadTag && dreadHostPtr != nullptr, 1)) {
            out = loadBe32(dreadHostPtr + off);
            return true;
        }
        uint32_t pa = 0;
        if (!Translate(ea, false, false, pa)) return false;
        if (const uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
            dreadTag = pg;
            dreadHostPtr = hp;
            out = loadBe32(hp + off);
            return true;
        }
        out = bus_.PpcRead32(pa);
        return true;
    }
    uint16_t hi, lo;
    if (!Read16(ea, hi) || !Read16(ea + 2, lo)) return false;
    out = (uint32_t(hi) << 16) | lo;
    return true;
}

bool EspressoCore::Read64(uint32_t ea, uint64_t& out) {
    uint32_t hi, lo;
    if (!Read32(ea, hi) || !Read32(ea + 4, lo)) return false;
    out = (uint64_t(hi) << 32) | lo;
    return true;
}

bool EspressoCore::Write8(uint32_t ea, uint8_t val) {
    uint32_t pg = ea & ~0xFFFu;
    if (__builtin_expect(pg == dwriteTag && dwriteHostPtr != nullptr, 1)) {
        uint32_t off = ea & 0xFFFu;
        bus_.InvalidatePpcReservations(dwritePaBase | off);
        dwriteHostPtr[off] = val;
        if (!bus_.CompatWindow()) jit::NotifyCodeWrite(dwriteHostPtr + (off & ~31u));
        return true;
    }
    if (pg == wgTag) { bus_.HW().WriteGather(wgCore, 1, val); return true; }
    uint32_t pa = 0;
    if (!Translate(ea, false, true, pa)) return false;
    if (uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
        dwriteTag = pg;
        dwriteHostPtr = hp;
        dwritePaBase = pa & ~0xFFFu;
        bus_.InvalidatePpcReservations(pa);
        hp[pa & 0xFFFu] = val;
        if (!bus_.CompatWindow()) jit::NotifyCodeWrite(hp + ((pa & 0xFFFu) & ~31u));
        return true;
    }
    if (pa >= 0x0C2A0000u && pa < 0x0C300000u) { wgTag = pg; wgCore = (pa - 0x0C2A0000u) >> 17; }
    bus_.PpcWrite8(pa, val);
    return true;
}

bool EspressoCore::Write16(uint32_t ea, uint16_t val) {
    uint32_t off = ea & 0xFFFu;
    if (__builtin_expect(off <= 0xFFEu, 1)) {
        uint32_t pg = ea & ~0xFFFu;
        if (__builtin_expect(pg == dwriteTag && dwriteHostPtr != nullptr, 1)) {
            bus_.InvalidatePpcReservations(dwritePaBase | off);
            storeBe16(dwriteHostPtr + off, val);
            if (!bus_.CompatWindow()) {
                const uint8_t* l0 = dwriteHostPtr + (off & ~31u);
                jit::NotifyCodeWrite(l0);
                if (((off + 1u) & ~31u) != (off & ~31u)) jit::NotifyCodeWrite(l0 + 32u);
            }
            return true;
        }
        if (pg == wgTag) { bus_.HW().WriteGather(wgCore, 2, val); return true; }
        uint32_t pa = 0;
        if (!Translate(ea, false, true, pa)) return false;
        if (uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
            dwriteTag = pg;
            dwriteHostPtr = hp;
            dwritePaBase = pa & ~0xFFFu;
            bus_.InvalidatePpcReservations(pa);
            storeBe16(hp + off, val);
            if (!bus_.CompatWindow()) {
                const uint8_t* l0 = hp + (off & ~31u);
                jit::NotifyCodeWrite(l0);
                if (((off + 1u) & ~31u) != (off & ~31u)) jit::NotifyCodeWrite(l0 + 32u);
            }
            return true;
        }
        if (pa >= 0x0C2A0000u && pa < 0x0C300000u) { wgTag = pg; wgCore = (pa - 0x0C2A0000u) >> 17; }
        bus_.PpcWrite16(pa, val);
        return true;
    }
    return Write8(ea, uint8_t(val >> 8)) && Write8(ea + 1, uint8_t(val));
}

bool EspressoCore::Write32(uint32_t ea, uint32_t val) {
    uint32_t off = ea & 0xFFFu;
    if (__builtin_expect(off <= 0xFFCu, 1)) {
        uint32_t pg = ea & ~0xFFFu;
        if (__builtin_expect(pg == dwriteTag && dwriteHostPtr != nullptr, 1)) {
            bus_.InvalidatePpcReservations(dwritePaBase | off);
            storeBe32(dwriteHostPtr + off, val);
            if (!bus_.CompatWindow()) {
                const uint8_t* l0 = dwriteHostPtr + (off & ~31u);
                jit::NotifyCodeWrite(l0);
                if (((off + 3u) & ~31u) != (off & ~31u)) jit::NotifyCodeWrite(l0 + 32u);
            }
            return true;
        }
        if (pg == wgTag) { bus_.HW().WriteGather(wgCore, 4, val); return true; }
        uint32_t pa = 0;
        if (!Translate(ea, false, true, pa)) return false;
        if (uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
            dwriteTag = pg;
            dwriteHostPtr = hp;
            dwritePaBase = pa & ~0xFFFu;
            bus_.InvalidatePpcReservations(pa);
            storeBe32(hp + off, val);
            if (!bus_.CompatWindow()) {
                const uint8_t* l0 = hp + (off & ~31u);
                jit::NotifyCodeWrite(l0);
                if (((off + 3u) & ~31u) != (off & ~31u)) jit::NotifyCodeWrite(l0 + 32u);
            }
            return true;
        }
        if (pa >= 0x0C2A0000u && pa < 0x0C300000u) { wgTag = pg; wgCore = (pa - 0x0C2A0000u) >> 17; }
        bus_.PpcWrite32(pa, val);
        return true;
    }
    return Write16(ea, uint16_t(val >> 16)) && Write16(ea + 2, uint16_t(val));
}

bool EspressoCore::Write64(uint32_t ea, uint64_t val) {
    return Write32(ea, uint32_t(val >> 32)) && Write32(ea + 4, uint32_t(val));
}

} // namespace espresso
