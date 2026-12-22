#include "debug/switches.h"
#include "host/platform.h"
#include <algorithm>
#include <string>
#include <cstdlib>
#include "cpu/powerpc/cpu.h"
#include "cpu/powerpc/jit.h"
#include "console/memory.h"
#include <cstdio>
#include <cstring>

namespace espresso {

// Outstanding inter-core interrupt requests, [sender][receiver], and the cores they are delivered to.
static uint8_t s_iciReq[3][3]; // 0 none, 1 sent and not yet seen by the receiver's handler, 3 being handled
static host::UnfairLock s_iciLock; // the cores may be on separate host threads

uint32_t EspressoCore::LoadReserve(uint32_t pa) {
    if (const uint8_t* p = bus_.GetPpcPhysPtr(pa & ~3u, 4)) {
        // Reservation first, then the read: a store that lands in between clears the reservation
        // or changes the word, and either makes the stwcx. fail.
        bus_.SetPpcReservation(coreId_, pa);
        reserveRaw = __atomic_load_n(reinterpret_cast<const uint32_t*>(p), __ATOMIC_SEQ_CST);
        return __builtin_bswap32(reserveRaw);
    }
    const uint32_t v = bus_.PpcRead32(pa);
    bus_.SetPpcReservation(coreId_, pa);
    return v;
}

bool EspressoCore::StoreConditional(uint32_t pa, uint32_t val) {
    if (!bus_.ConsumePpcReservation(coreId_, pa)) return false;
    if (uint8_t* p = bus_.GetPpcPhysPtr(pa & ~3u, 4)) {
        uint32_t expect = reserveRaw;
        if (!__atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(p), &expect, __builtin_bswap32(val), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return false;
        if (!bus_.CompatWindow()) {
            const uint8_t* line = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(p) & ~uintptr_t(31));
            jit::NotifyCodeWrite(line);
        }
    } else {
        bus_.PpcWrite32(pa, val);
    }
    bus_.InvalidatePpcReservations(pa); // the other cores' reservations on this line are gone
    return true;
}
static EspressoCore* s_cores[3];

EspressoCore::EspressoCore(console::Bus& bus, uint32_t coreId)
    : pir(coreId), reserveMaskPtr(bus.PpcReserveMaskPtr()), bus_(bus), coreId_(coreId) {
    Reset(0xFFF00100u);
}

void EspressoCore::Reset(uint32_t startPc) {
    std::memset(gpr, 0, sizeof(gpr));
    std::memset(fpr, 0, sizeof(fpr));
    std::memset(ps1, 0, sizeof(ps1));
    std::memset(sprg, 0, sizeof(sprg));
    std::memset(sr, 0, sizeof(sr));
    std::memset(ibatU, 0, sizeof(ibatU));
    std::memset(ibatL, 0, sizeof(ibatL));
    std::memset(dbatU, 0, sizeof(dbatU));
    std::memset(dbatL, 0, sizeof(dbatL));
    std::memset(gqr, 0, sizeof(gqr));

    pc = startPc;
    npc = startPc + 4;
    lr = 0;
    ctr = 0;
    cr = 0;
    xer = 0;
    fpscr = 0;
    msr = MSR_IP | MSR_ME;
    srr0 = srr1 = dar = dsisr = sdr1 = 0;
    pir = coreId_;
    pvr = 0x70010201u; // Espresso retail PVR
    hid0 = hid1 = hid2 = hid4 = hid5 = l2cr = 0;
    wpar = iabr = dabr = ear = scr = car = bcr = wpsar = wpsdr = 0;
    tb = tbOrigin = 0;
    tbWritten = false;
    dec = 0xFFFFFFFFu;
    decPending = false;
    iciPending = false;
    idleSyscall = false;
    idleSyscallReturn = 0;
    idleReturnSteps = 0;
    if (coreId_ < 3) {
        s_cores[coreId_] = this;
        for (uint32_t k = 0; k < 3; k++) s_iciReq[coreId_][k] = s_iciReq[k][coreId_] = false;
    }
    reserveValid = false;
    bus_.ClearPpcReservation(coreId_);
    steps = 0;
    MmuChanged();
}

void EspressoCore::RaiseException(uint32_t vector, uint32_t srr1Flags) {
    if (probeOnly) return;
    // ppc.fault.dump=<dir>: on the first user-mode null access, save the code around LR and the stack.
    if (vector == EXC_DSI && dar < 0x1000u && (msr & 0x4000u)) {
        static const char* s_dir = debug::Value("ppc.fault.dump");
        static bool s_done = false;
        if (s_dir && !s_done) {
            s_done = true;
            auto dump = [&](const char* name, uint32_t from, uint32_t len) {
                std::string path = std::string(s_dir) + "/" + name;
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    for (uint32_t a2 = from; a2 < from + len; a2 += 4u) {
                        uint32_t pa = 0;
                        probeOnly = true;
                        bool ok = Translate(a2, true, false, pa) || Translate(a2, false, false, pa);
                        probeOnly = false;
                        uint32_t w = ok ? bus_.PpcRead32(pa) : 0u;
                        uint8_t be[4] = { uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w) };
                        std::fwrite(be, 1, 4, f);
                    }
                    std::fclose(f);
                }
            };
            std::printf("[FAULT-DUMP] pc=%08x lr=%08x r1=%08x dar=%08x; code from %08x\n", pc, lr, gpr[1], dar, (lr & ~0xFFFFu) - 0x10000u);
            dump("fault_code.bin", (lr & ~0xFFFFu) - 0x10000u, 0x40000u);
            dump("fault_data.bin", 0x10340000u, 0x50000u);
            dump("fault_stack.bin", gpr[1] & ~3u, 0x400u);
        }
    }
    static uint32_t s_excLog = 0;
    if ((vector != EXC_DSI && vector != EXC_SC && vector != EXC_EXT && vector != EXC_DEC && vector != EXC_ICI && s_excLog++ < 12)) {
        std::printf("[PPC%u-EXC] vec=0x%04x PC=0x%08x LR=0x%08x MSR=0x%08x DAR=0x%08x DSISR=0x%08x srr1Flags=0x%08x\n",
                    coreId_, vector, pc, lr, msr, dar, dsisr, srr1Flags);
    }
    srr0 = (vector == EXC_SC || vector == EXC_TRACE) ? npc : pc;
    if (vector == EXC_SC && (msr & MSR_PR) != 0 && gpr[0] == kIdleSyscallNum) {
        idleSyscall = true;
        idleSyscallReturn = srr0;
        idleReturnSteps = steps;
    } else {
        idleSyscall = false;
    }
    srr1 = (msr & 0x87C0FFFFu) | (srr1Flags & 0x783F0000u);
    // Clear EE, PR, FP, FE0, SE, BE, FE1, IR, DR, RI; set LE from ILE
    uint32_t le = (msr & MSR_ILE) ? MSR_LE : 0u;
    msr = (msr & ~(MSR_POW | MSR_EE | MSR_PR | MSR_FP | MSR_FE0 | MSR_SE | MSR_BE | MSR_FE1 | MSR_IR | MSR_DR | MSR_RI | MSR_LE)) | le;
    uint32_t base = (msr & MSR_IP) ? 0xFFF00000u : 0x00000000u;
    npc = base | vector;
    reserveValid = false;
    bus_.ClearPpcReservation(coreId_);
    FlushTlb();
}

void EspressoCore::CheckInterrupts(bool extIrqPending) {
    if (!(msr & MSR_EE)) return;
    if (extIrqPending) {
        RaiseException(EXC_EXT);
        pc = npc;
        npc = pc + 4;
    } else if (iciPending) {
        // Everything sent so far is now the handler's to deal with; anything sent from here on, by any
        // core, raises the interrupt again once the handler has acknowledged.
        s_iciLock.lock();
        iciPending = false;
        if (coreId_ < 3) for (uint32_t m = 0; m < 3; m++) if (s_iciReq[m][coreId_] == 1) s_iciReq[m][coreId_] = 3;
        s_iciLock.unlock();
        RaiseException(EXC_ICI);
        pc = npc;
        npc = pc + 4;
    } else if (decPending) {
        decPending = false;
        RaiseException(EXC_DEC);
        pc = npc;
        npc = pc + 4;
    }
}

void EspressoCore::UpdateCR0(uint32_t val) {
    int32_t s = int32_t(val);
    uint32_t c = (s < 0) ? 8u : ((s > 0) ? 4u : 2u);
    if (xer & 0x80000000u) c |= 1u; // SO
    cr = (cr & 0x0FFFFFFFu) | (c << 28);
}

void EspressoCore::UpdateCRField(uint32_t field, int32_t a, int32_t b) {
    uint32_t c = (a < b) ? 8u : ((a > b) ? 4u : 2u);
    if (xer & 0x80000000u) c |= 1u;
    uint32_t shift = (7u - field) * 4u;
    cr = (cr & ~(0xFu << shift)) | (c << shift);
}

void EspressoCore::UpdateCRFieldU(uint32_t field, uint32_t a, uint32_t b) {
    uint32_t c = (a < b) ? 8u : ((a > b) ? 4u : 2u);
    if (xer & 0x80000000u) c |= 1u;
    uint32_t shift = (7u - field) * 4u;
    cr = (cr & ~(0xFu << shift)) | (c << shift);
}

bool EspressoCore::CondMet(uint32_t bo, uint32_t bi) {
    bool ctrOk = true;
    if (!(bo & 0x04u)) {
        ctr--;
        ctrOk = (bo & 0x02u) ? (ctr == 0) : (ctr != 0);
    }
    bool condOk = true;
    if (!(bo & 0x10u)) {
        bool bit = ((cr >> (31u - bi)) & 1u) != 0;
        bool want = (bo & 0x08u) != 0;
        condOk = (bit == want);
    }
    return ctrOk && condOk;
}

uint32_t EspressoCore::ReadSpr(uint32_t spr) {
    switch (spr) {
    case 1:   return xer;
    case 8:   return lr;
    case 9:   return ctr;
    case 18:  return dsisr;
    case 19:  return dar;
    case 22:  return dec;
    case 25:  return sdr1;
    case 26:  return srr0;
    case 27:  return srr1;
    case 268: return uint32_t(ReadTimeBase() & 0xFFFFFFFFu); // TBL (read)
    case 269: return uint32_t(ReadTimeBase() >> 32);         // TBU (read)
    case 272: return sprg[0];
    case 273: return sprg[1];
    case 274: return sprg[2];
    case 275: return sprg[3];
    case 282: return ear;
    case 284: return uint32_t(ReadTimeBase() & 0xFFFFFFFFu);
    case 285: return uint32_t(ReadTimeBase() >> 32);
    case 287: return pvr;
    // IBAT0..3
    case 528: return ibatU[0]; case 529: return ibatL[0];
    case 530: return ibatU[1]; case 531: return ibatL[1];
    case 532: return ibatU[2]; case 533: return ibatL[2];
    case 534: return ibatU[3]; case 535: return ibatL[3];
    // DBAT0..3
    case 536: return dbatU[0]; case 537: return dbatL[0];
    case 538: return dbatU[1]; case 539: return dbatL[1];
    case 540: return dbatU[2]; case 541: return dbatL[2];
    case 542: return dbatU[3]; case 543: return dbatL[3];
    // IBAT4..7 (750CL / Espresso high BATs)
    case 560: return ibatU[4]; case 561: return ibatL[4];
    case 562: return ibatU[5]; case 563: return ibatL[5];
    case 564: return ibatU[6]; case 565: return ibatL[6];
    case 566: return ibatU[7]; case 567: return ibatL[7];
    // DBAT4..7
    case 568: return dbatU[4]; case 569: return dbatL[4];
    case 570: return dbatU[5]; case 571: return dbatL[5];
    case 572: return dbatU[6]; case 573: return dbatL[6];
    case 574: return dbatU[7]; case 575: return dbatL[7];
    // UGQR0..7 (User-mode aliases of GQR0..7)
    case 896: case 897: case 898: case 899:
    case 900: case 901: case 902: case 903:
        return gqr[spr - 896];
    case 904: return 0; // Espresso DMA_STAT (queue empty / idle)
    case 905: return wpar & ~3u; // Espresso UWPAR (User-mode WPAR, BNE=0)
    case 906: case 922: return dmaU;
    case 907: case 923: return dmaL;
    // GQR0..7
    case 912: case 913: case 914: case 915:
    case 916: case 917: case 918: case 919:
        return gqr[spr - 912];
    case 920: return hid2;
    case 921: return wpar;
    case 936: return mmcr0;
    case 937: return pmc[0];
    case 938: return pmc[1];
    case 939: return sia;
    case 940: return mmcr1;
    case 941: return pmc[2];
    case 942: return pmc[3];
    case 943: return hid5; // Espresso HID5
    case 944: return pcsr; // PCSR
    case 945: return scr;
    case 946: return car;
    case 947: { // inter-core interrupt request bits read back as "still outstanding"
        uint32_t v = bcr & ~0x001C0000u;
        if (coreId_ < 3) for (uint32_t n = 0; n < 3; n++) if (n == coreId_ ? (bcr & (0x00100000u >> n)) != 0 : s_iciReq[coreId_][n]) v |= 0x00100000u >> n;
        return v;
    }
    case 948: return wpsar;
    case 949: return wpsdr;
    case 952: return mmcr0;
    case 953: return pmc[0];
    case 954: return pmc[1];
    case 955: return sia;
    case 956: return mmcr1;
    case 957: return pmc[2];
    case 958: return pmc[3];
    case 976: case 977: case 978: case 979:
    case 980: case 981: case 982: case 983:
    case 984: case 985: case 986: case 987:
    case 988: case 989: case 990: case 991:
        return espressoSpr[spr - 976];
    case 1007: return pir; // Espresso PIR (Core ID 0/1/2)
    case 1008: return hid0;
    case 1009: return hid1;
    case 1010: return iabr;
    case 1011: return hid4; // 750CL / Espresso HID4
    case 1013: return dabr;
    case 1017: return l2cr;
    case 1019: return ictc;
    case 1020: return thrm[0];
    case 1021: return thrm[1];
    case 1022: return thrm[2];
    case 1023: return pir; // Standard PPC PIR alias
    default:
        std::printf("[PPC%u] Unhandled mfspr %u at PC=0x%08x\n", coreId_, spr, pc);
        return 0;
    }
}

void EspressoCore::WriteSpr(uint32_t spr, uint32_t val) {
    switch (spr) {
    case 1:   xer = val; break;
    case 8:   lr = val; break;
    case 9:   ctr = val; break;
    case 18:  dsisr = val; break;
    case 19:  dar = val; break;
    case 22:  dec = val; decPending = false; break;
    case 25:  sdr1 = val; MmuChanged(); break;
    case 26:  srr0 = val; break;
    case 27:  srr1 = val; break;
    case 272: sprg[0] = val; break;
    case 273: sprg[1] = val; break;
    case 274: sprg[2] = val; break;
    case 275: sprg[3] = val; break;
    case 282: ear = val; break;
    case 284: // TBL
    case 285: { // TBU
        const uint64_t next = spr == 284 ? ((tb & 0xFFFFFFFF00000000ull) | val)
                                         : ((tb & 0xFFFFFFFFull) | (uint64_t(val) << 32));
        tbOrigin += next - tb; // unsigned wrap also covers backwards adjustments
        tb = next;
        tbWritten = true;
        break;
    }
    // IBAT0..3
    case 528: ibatU[0] = val; MmuChanged(); break; case 529: ibatL[0] = val; MmuChanged(); break;
    case 530: ibatU[1] = val; MmuChanged(); break; case 531: ibatL[1] = val; MmuChanged(); break;
    case 532: ibatU[2] = val; MmuChanged(); break; case 533: ibatL[2] = val; MmuChanged(); break;
    case 534: ibatU[3] = val; MmuChanged(); break; case 535: ibatL[3] = val; MmuChanged(); break;
    // IBAT4..7
    case 560: ibatU[4] = val; MmuChanged(); break; case 561: ibatL[4] = val; MmuChanged(); break;
    case 562: ibatU[5] = val; MmuChanged(); break; case 563: ibatL[5] = val; MmuChanged(); break;
    case 564: ibatU[6] = val; MmuChanged(); break; case 565: ibatL[6] = val; MmuChanged(); break;
    case 566: ibatU[7] = val; MmuChanged(); break; case 567: ibatL[7] = val; MmuChanged(); break;
    // DBAT0..7
    case 536: case 537: case 538: case 539: case 540: case 541: case 542: case 543:
    case 568: case 569: case 570: case 571: case 572: case 573: case 574: case 575: {
        uint32_t idx = (spr >= 568) ? (4u + ((spr - 568) >> 1)) : ((spr - 536) >> 1);
        if ((spr & 1u) == 0) dbatU[idx] = val; else dbatL[idx] = val;
        MmuChanged();
        break;
    }
    // UGQR0..7
    case 896: case 897: case 898: case 899:
    case 900: case 901: case 902: case 903:
        gqr[spr - 896] = val; break;
    case 904: case 905: break;
    case 1008: // HID0: ICFI (bit 11) flash-invalidates the whole I-cache
        if (val & 0x800u) jit::NotifyFlushAll();
        hid0 = val & ~0x800u;
        break;
    case 906: case 922: dmaU = val; break;
    case 907: case 923: {
        dmaL = val;
        if (val & 2u) { // T=1: Trigger Locked Cache DMA transfer!
            uint32_t memAddr = dmaU & ~31u; // Physical address in RAM
            uint32_t lcAddr  = dmaL & ~31u; // Effective (virtual) address in Locked Cache
            bool     isLoad  = (dmaL & 0x10u) != 0; // LD=1: MEM -> LC, LD=0: LC -> MEM
            uint32_t blocks  = ((dmaU & 0x1Fu) << 2) | ((dmaL >> 2) & 3u);
            if (blocks == 0) blocks = 128u;
            uint32_t bytes = blocks * 32u;
            static uint32_t s_lcLog = 0;
            if (s_lcLog++ < 8) {
                std::printf("[LC-DMA] %s mem=0x%08x lc=0x%08x bytes=%u\n",
                            isLoad ? "LOAD(MEM->LC)" : "STORE(LC->MEM)", memAddr, lcAddr, bytes);
            }
            for (uint32_t off = 0; off < bytes; ) {
                const uint32_t srcEa = isLoad ? (memAddr + off) : (lcAddr + off);
                const uint32_t dstEa = isLoad ? (lcAddr + off) : (memAddr + off);
                const uint32_t chunk = std::min({bytes - off, 0x1000u - (srcEa & 0xFFFu), 0x1000u - (dstEa & 0xFFFu)});
                // Broadway supplies the physical RAM address in DMAU. Keep
                // Espresso's translated path for Cafe address spaces.
                const bool physical = bus_.CompatWindow();
                uint32_t srcPa = srcEa, dstPa = dstEa;
                uint8_t* sp = ((physical && isLoad) || Translate(srcEa, false, false, srcPa)) ? bus_.GetPpcPhysPtr(srcPa, chunk) : nullptr;
                uint8_t* dp = ((physical && !isLoad) || Translate(dstEa, false, true, dstPa))  ? bus_.GetPpcPhysPtr(dstPa, chunk) : nullptr;
                if (sp && dp) {
                    std::memmove(dp, sp, chunk);
                    if (!physical && !isLoad) {
                        uintptr_t a = reinterpret_cast<uintptr_t>(dp) & ~uintptr_t(31);
                        uintptr_t e = reinterpret_cast<uintptr_t>(dp) + chunk;
                        for (; a < e; a += 32u) jit::NotifyCodeWrite(reinterpret_cast<const uint8_t*>(a));
                    }
                    off += chunk;
                } else if (physical) {
                    break;
                } else {
                    uint32_t v = 0;
                    if (Read32(srcEa, v)) Write32(dstEa, v);
                    off += 4u;
                }
            }
            dmaL &= ~2u;
        }
        break;
    }
    // GQR0..7
    case 912: case 913: case 914: case 915:
    case 916: case 917: case 918: case 919:
        gqr[spr - 912] = val; break;
    case 920: hid2 = val; break;
    case 921: wpar = val; break;
    case 936: mmcr0 = val; break;
    case 937: pmc[0] = val; break;
    case 938: pmc[1] = val; break;
    case 939: sia = val; break;
    case 940: mmcr1 = val; break;
    case 941: pmc[2] = val; break;
    case 942: pmc[3] = val; break;
    case 943: hid5 = val; break;
    case 944: pcsr = val; break;
    case 945: scr = val; break;
    case 946: car = val; break;
    case 947: {
        // Bits 20..18 belong to cores 0..2. A sender writes the target's bit together with its own; the
        // receiving core's handler acknowledges by writing the register back with its own bit clear.
        if (coreId_ < 3) {
            s_iciLock.lock();
            if (!(val & (0x00100000u >> coreId_))) {
                // A request repeated while the handler was already running must not be swallowed by this
                // acknowledge: it gets one more pass.
                bool again = false;
                for (uint32_t m = 0; m < 3; m++) {
                    if (s_iciReq[m][coreId_] == 1) again = true;
                    else s_iciReq[m][coreId_] = 0;
                }
                iciPending = again;
            }
            for (uint32_t n = 0; n < 3; n++) {
                if (n == coreId_ || !(val & (0x00100000u >> n))) continue;
                s_iciReq[coreId_][n] = 1;
                if (s_cores[n]) s_cores[n]->iciPending = true;
            }
            s_iciLock.unlock();
        }
        bcr = val;
        break;
    }
    case 948: wpsar = val; break;
    case 949: wpsdr = val; break;
    case 952: mmcr0 = val; break;
    case 953: pmc[0] = val; break;
    case 954: pmc[1] = val; break;
    case 955: sia = val; break;
    case 956: mmcr1 = val; break;
    case 957: pmc[2] = val; break;
    case 958: pmc[3] = val; break;
    case 976: case 977: case 978: case 979:
    case 980: case 981: case 982: case 983:
    case 984: case 985: case 986: case 987:
    case 988: case 989: case 990: case 991:
        espressoSpr[spr - 976] = val; break;
    // (HID0 handled above)
    case 1009: hid1 = val; break;
    case 1010: iabr = val; break;
    case 1011: hid4 = val; MmuChanged(); break;
    case 1013: dabr = val; break;
    case 1017: l2cr = val & ~0x00200000u; break; // clear L2I (invalidate completes instantly)
    case 1019: ictc = val; break;
    case 1020: thrm[0] = val; break;
    case 1021: thrm[1] = val; break;
    case 1022: thrm[2] = val; break;
    default:
        std::printf("[PPC%u] Unhandled mtspr %u <- 0x%08x at PC=0x%08x\n", coreId_, spr, val, pc);
        break;
    }
}

} // namespace espresso
