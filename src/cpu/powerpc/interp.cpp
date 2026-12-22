#include "debug/switches.h"
#include <cstdlib>
#include "cpu/powerpc/cpu.h"
#include "cpu/powerpc/interp_bits.h"
#include "cpu/powerpc/jit.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include <cmath>
#include <cstdio>
#include <cstring>

namespace espresso {

static inline uint32_t rotl32(uint32_t v, uint32_t n) {
    n &= 31u;
    return n ? ((v << n) | (v >> (32u - n))) : v;
}

static inline uint32_t ppcMask(uint32_t mb, uint32_t me) {
    uint32_t m1 = 0xFFFFFFFFu >> mb;
    uint32_t m2 = 0xFFFFFFFFu << (31u - me);
    return (mb <= me) ? (m1 & m2) : (m1 | m2);
}

static inline uint16_t bswap16(uint16_t v) { return uint16_t((v >> 8) | (v << 8)); }
static inline uint32_t bswap32(uint32_t v) {
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}

uint32_t EspressoCore::TbDivider() {
    static const uint32_t s_div = [](){
        const char* e = debug::Value("ppc.timebase.div");
        long v = e ? std::strtol(e, nullptr, 10) : 20; // hardware: 1.243 GHz core / 62.156 MHz timebase
        return uint32_t(v < 1 ? 1 : v);
    }();
    return s_div;
}

uint32_t EspressoCore::RunQuantum(uint32_t budget) {
    if (__builtin_expect(halted, 0)) return 0;
    if (__builtin_expect(trace, 0)) return Step() ? 1u : 0u;
    if (__builtin_expect(jit::Enabled(), 1)) return jit::Run(*this, budget);

    uint32_t done = 0;
    auto& hw = bus_.HW();
    while (done < budget && !halted) {
        if (__builtin_expect(IsHookPc(pc), 0)) break;
        Step();
        done++;
        if (__builtin_expect(decPending, 0)) break;
        if (__builtin_expect(iciPending && (msr & MSR_EE) != 0, 0)) break;
        if (__builtin_expect((msr & MSR_EE) != 0 && hw.HasPpcPendingIRQ(coreId_), 0)) break;
    }
    return done;
}

bool EspressoCore::Step() {
    if (halted) return false;

    // Advance timebase & decrementer
    AdvanceTime(1u);

    // Fetch instruction (fast 1-entry 4 KiB direct-pointer I-TLB cache)
    uint32_t insn = 0;
    uint32_t pcPage = pc & ~0xFFFu;
    if (__builtin_expect(pcPage == ifetchTag && ifetchHostPtr != nullptr, 1)) {
        uint32_t raw;
        std::memcpy(&raw, ifetchHostPtr + (pc & 0xFFFu), 4);
        insn = __builtin_bswap32(raw);
    } else {
        uint32_t pa = 0;
        if (!Translate(pc, true, false, pa)) {
            pc = npc;
            npc = pc + 4;
            return true;
        }
        if (const uint8_t* hp = bus_.GetPpcPhysPtr(pa & ~0xFFFu, 0x1000u)) {
            ifetchTag = pcPage;
            ifetchHostPtr = hp;
            uint32_t raw;
            std::memcpy(&raw, hp + (pa & 0xFFFu), 4);
            insn = __builtin_bswap32(raw);
        } else {
            insn = bus_.PpcRead32(pa);
        }
    }
    steps++;

    if (__builtin_expect(trace, 0)) {
        std::printf("[PPC%u] PC=0x%08x insn=0x%08x r1=0x%08x r3=0x%08x msr=0x%08x\n",
                    coreId_, pc, insn, gpr[1], gpr[3], msr);
    }

    ExecInsn(insn);
    return true;
}

// Executes one already-fetched instruction at `pc` and advances pc (also used by the JIT as its fallback).
void EspressoCore::ExecInsn(uint32_t insn) {
    npc = pc + 4;
    uint32_t op = insn >> 26;
    uint32_t rd = (insn >> 21) & 31u;
    uint32_t ra = (insn >> 16) & 31u;
    uint32_t rb = (insn >> 11) & 31u;
    int16_t  simm = int16_t(insn & 0xFFFFu);
    uint16_t uimm = uint16_t(insn & 0xFFFFu);
    auto ra0 = [&]() -> uint32_t { return ra ? gpr[ra] : 0u; };

    switch (op) {
    case 3: { // twi
        uint32_t to = rd;
        int32_t a = int32_t(gpr[ra]);
        int32_t b = int32_t(simm);
        bool trap = ((to & 16) && a < b) || ((to & 8) && a > b) || ((to & 4) && a == b) ||
                    ((to & 2) && uint32_t(a) < uint32_t(b)) || ((to & 1) && uint32_t(a) > uint32_t(b));
        if (trap) RaiseException(EXC_PROGRAM, 0x00020000u);
        break;
    }
    case 4:
        ExecOp4(insn);
        break;
    case 7: // mulli
        gpr[rd] = uint32_t(int32_t(gpr[ra]) * int32_t(simm));
        break;
    case 8: { // subfic
        uint64_t res = uint64_t(~gpr[ra]) + uint64_t(uint32_t(int32_t(simm))) + 1ull;
        gpr[rd] = uint32_t(res);
        if (res >> 32) xer |= 0x20000000u; else xer &= ~0x20000000u;
        break;
    }
    case 10: // cmpli
        UpdateCRFieldU((insn >> 23) & 7u, gpr[ra], uimm);
        break;
    case 11: // cmpi
        UpdateCRField((insn >> 23) & 7u, int32_t(gpr[ra]), int32_t(simm));
        break;
    case 12: // addic
    case 13: { // addic.
        uint64_t res = uint64_t(gpr[ra]) + uint64_t(uint32_t(int32_t(simm)));
        gpr[rd] = uint32_t(res);
        if (res >> 32) xer |= 0x20000000u; else xer &= ~0x20000000u;
        if (op == 13) UpdateCR0(gpr[rd]);
        break;
    }
    case 14: // addi
        gpr[rd] = ra0() + uint32_t(int32_t(simm));
        break;
    case 15: // addis
        gpr[rd] = ra0() + (uint32_t(uimm) << 16);
        break;
    case 16: { // bc / bca / bcl / bcla
        if (CondMet(rd, ra)) {
            if (insn & 1u) lr = pc + 4;
            int32_t bd = int32_t(int16_t(insn & 0xFFFCu));
            npc = (insn & 2u) ? uint32_t(bd) : (pc + uint32_t(bd));
        }
        break;
    }
    case 17: // sc (System Call)
        RaiseException(EXC_SC);
        break;
    case 18: { // b / ba / bl / bla
        if (insn & 1u) lr = pc + 4;
        int32_t li = int32_t((insn & 0x03FFFFFCu) << 6) >> 6;
        npc = (insn & 2u) ? uint32_t(li) : (pc + uint32_t(li));
        break;
    }
    case 19:
        ExecOp19(insn);
        break;
    case 20: { // rlwimi
        uint32_t sh = rb;
        uint32_t mb = (insn >> 6) & 31u;
        uint32_t me = (insn >> 1) & 31u;
        uint32_t m = ppcMask(mb, me);
        uint32_t r = rotl32(gpr[rd], sh);
        gpr[ra] = (r & m) | (gpr[ra] & ~m);
        if (insn & 1u) UpdateCR0(gpr[ra]);
        break;
    }
    case 21: { // rlwinm
        uint32_t sh = rb;
        uint32_t mb = (insn >> 6) & 31u;
        uint32_t me = (insn >> 1) & 31u;
        gpr[ra] = rotl32(gpr[rd], sh) & ppcMask(mb, me);
        if (insn & 1u) UpdateCR0(gpr[ra]);
        break;
    }
    case 23: { // rlwnm
        uint32_t sh = gpr[rb] & 31u;
        uint32_t mb = (insn >> 6) & 31u;
        uint32_t me = (insn >> 1) & 31u;
        gpr[ra] = rotl32(gpr[rd], sh) & ppcMask(mb, me);
        if (insn & 1u) UpdateCR0(gpr[ra]);
        break;
    }
    case 24: gpr[ra] = gpr[rd] | uimm; break;                 // ori
    case 25: gpr[ra] = gpr[rd] | (uint32_t(uimm) << 16); break; // oris
    case 26: gpr[ra] = gpr[rd] ^ uimm; break;                 // xori
    case 27: gpr[ra] = gpr[rd] ^ (uint32_t(uimm) << 16); break; // xoris
    case 28: gpr[ra] = gpr[rd] & uimm; UpdateCR0(gpr[ra]); break; // andi.
    case 29: gpr[ra] = gpr[rd] & (uint32_t(uimm) << 16); UpdateCR0(gpr[ra]); break; // andis.
    case 31:
        ExecOp31(insn);
        break;
    // Loads & Stores (D-form)
    case 32: case 33: { // lwz / lwzu
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        uint32_t v = 0;
        if (Read32(ea, v)) { gpr[rd] = v; if (op == 33) gpr[ra] = ea; }
        break;
    }
    case 34: case 35: { // lbz / lbzu
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        uint8_t v = 0;
        if (Read8(ea, v)) { gpr[rd] = v; if (op == 35) gpr[ra] = ea; }
        break;
    }
    case 36: case 37: { // stw / stwu
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        if (Write32(ea, gpr[rd]) && op == 37) gpr[ra] = ea;
        break;
    }
    case 38: case 39: { // stb / stbu
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        if (Write8(ea, uint8_t(gpr[rd])) && op == 39) gpr[ra] = ea;
        break;
    }
    case 40: case 41: { // lhz / lhzu
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        uint16_t v = 0;
        if (Read16(ea, v)) { gpr[rd] = v; if (op == 41) gpr[ra] = ea; }
        break;
    }
    case 42: case 43: { // lha / lhau
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        uint16_t v = 0;
        if (Read16(ea, v)) { gpr[rd] = uint32_t(int32_t(int16_t(v))); if (op == 43) gpr[ra] = ea; }
        break;
    }
    case 44: case 45: { // sth / sthu
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        if (Write16(ea, uint16_t(gpr[rd])) && op == 45) gpr[ra] = ea;
        break;
    }
    case 46: { // lmw
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        for (uint32_t r = rd; r < 32; r++, ea += 4) {
            uint32_t v = 0;
            if (!Read32(ea, v)) break;
            gpr[r] = v;
        }
        break;
    }
    case 47: { // stmw
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        for (uint32_t r = rd; r < 32; r++, ea += 4) {
            if (!Write32(ea, gpr[r])) break;
        }
        break;
    }
    case 48: case 49: { // lfs / lfsu
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        uint32_t v = 0;
        if (Read32(ea, v)) {
            double d = double(u32ToF32(v));
            fpr[rd] = d; ps1[rd] = d;
            if (op == 49) gpr[ra] = ea;
        }
        break;
    }
    case 50: case 51: { // lfd / lfdu
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        uint64_t v = 0;
        if (Read64(ea, v)) {
            fpr[rd] = u64ToF64(v);
            if (op == 51) gpr[ra] = ea;
        }
        break;
    }
    case 52: case 53: { // stfs / stfsu
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        if (Write32(ea, f32ToU32(float(fpr[rd]))) && op == 53) gpr[ra] = ea;
        break;
    }
    case 54: case 55: { // stfd / stfdu
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + uint32_t(int32_t(simm));
        if (Write64(ea, f64ToU64(fpr[rd])) && op == 55) gpr[ra] = ea;
        break;
    }
    case 56: case 57: { // psq_l / psq_lu
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        int32_t d = int32_t(insn & 0xFFFu);
        if (d & 0x800) d |= ~0xFFF;
        uint32_t ea = ra0() + uint32_t(d);
        if (PsqLoad(ea, (insn >> 15) & 1u, (insn >> 12) & 7u, rd) && op == 57) gpr[ra] = ea;
        break;
    }
    case 60: case 61: { // psq_st / psq_stu
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        int32_t d = int32_t(insn & 0xFFFu);
        if (d & 0x800) d |= ~0xFFF;
        uint32_t ea = ra0() + uint32_t(d);
        if (PsqStore(ea, (insn >> 15) & 1u, (insn >> 12) & 7u, rd) && op == 61) gpr[ra] = ea;
        break;
    }
    case 59:
        ExecOp59(insn);
        break;
    case 63:
        ExecOp63(insn);
        break;
    default:
        // A fault in the exception vector can repeat indefinitely.
        // Bound diagnostics without changing program exception delivery.
        static thread_local unsigned reported = 0;
        if (reported < 64) {
            std::printf("[PPC%u] Unhandled primary opcode %u (insn=0x%08x) at PC=0x%08x\n", coreId_, op, insn, pc);
            if (++reported == 64) std::printf("[PPC] Further primary opcode diagnostics suppressed on this thread\n");
        }
        RaiseException(EXC_PROGRAM, 0x00080000u);
        break;
    }

    pc = npc;
}

void EspressoCore::ExecOp19(uint32_t insn) {
    uint32_t xo = (insn >> 1) & 1023u;
    uint32_t rd = (insn >> 21) & 31u;
    uint32_t ra = (insn >> 16) & 31u;
    uint32_t rb = (insn >> 11) & 31u;

    auto getCrBit = [&](uint32_t b) -> uint32_t { return (cr >> (31u - b)) & 1u; };
    auto setCrBit = [&](uint32_t b, uint32_t v) {
        uint32_t sh = 31u - b;
        cr = (cr & ~(1u << sh)) | ((v & 1u) << sh);
    };

    switch (xo) {
    case 0: { // mcrf
        uint32_t bf = (insn >> 23) & 7u;
        uint32_t bfa = (insn >> 18) & 7u;
        uint32_t val = (cr >> ((7u - bfa) * 4u)) & 0xFu;
        uint32_t sh = (7u - bf) * 4u;
        cr = (cr & ~(0xFu << sh)) | (val << sh);
        break;
    }
    case 16: { // bclr / bclrl
        if (CondMet(rd, ra)) {
            uint32_t target = lr & ~3u;
            if (insn & 1u) lr = pc + 4;
            npc = target;
        }
        break;
    }
    case 33:  setCrBit(rd, ~(getCrBit(ra) | getCrBit(rb))); break; // crnor
    case 50: { // rfi (Return From Interrupt!)
        uint32_t mask = 0x87C0FF73u;
        msr = (msr & ~mask) | (srr1 & mask);
        msr &= ~MSR_POW;
        npc = srr0 & ~3u;
        if (idleSyscall) {
            if (npc != idleSyscallReturn) idleSyscall = false; // the kernel switched threads
            else idleReturnSteps = steps;
        }
        FlushTlb();
        break;
    }
    case 129: setCrBit(rd, getCrBit(ra) & ~getCrBit(rb)); break; // crandc
    case 150: break; // isync
    case 193: setCrBit(rd, getCrBit(ra) ^ getCrBit(rb)); break;  // crxor
    case 225: setCrBit(rd, ~(getCrBit(ra) & getCrBit(rb))); break; // crnand
    case 257: setCrBit(rd, getCrBit(ra) & getCrBit(rb)); break;  // crand
    case 289: setCrBit(rd, ~(getCrBit(ra) ^ getCrBit(rb))); break; // creqv
    case 417: setCrBit(rd, getCrBit(ra) | ~getCrBit(rb)); break; // crorc
    case 449: setCrBit(rd, getCrBit(ra) | getCrBit(rb)); break;  // cror
    case 528: { // bcctr / bcctrl
        if (CondMet(rd | 4u, ra)) {
            uint32_t target = ctr & ~3u;
            if (insn & 1u) lr = pc + 4;
            npc = target;
        }
        break;
    }
    default:
        std::printf("[PPC%u] Unhandled op19 xo=%u (insn=0x%08x) at PC=0x%08x\n", coreId_, xo, insn, pc);
        RaiseException(EXC_PROGRAM, 0x00080000u);
        break;
    }
}

void EspressoCore::ExecOp31(uint32_t insn) {
    uint32_t xo = (insn >> 1) & 1023u;
    uint32_t rd = (insn >> 21) & 31u;
    uint32_t ra = (insn >> 16) & 31u;
    uint32_t rb = (insn >> 11) & 31u;
    bool rc = (insn & 1u) != 0;
    auto ra0 = [&]() -> uint32_t { return ra ? gpr[ra] : 0u; };
    auto setCA = [&](bool ca) { if (ca) xer |= 0x20000000u; else xer &= ~0x20000000u; };
    bool ca = (xer & 0x20000000u) != 0;

    switch (xo) {
    case 0:   UpdateCRField((insn >> 23) & 7u, int32_t(gpr[ra]), int32_t(gpr[rb])); break; // cmp
    case 4: { // tw
        uint32_t to = rd;
        int32_t a = int32_t(gpr[ra]), b = int32_t(gpr[rb]);
        bool trap = ((to & 16) && a < b) || ((to & 8) && a > b) || ((to & 4) && a == b) ||
                    ((to & 2) && uint32_t(a) < uint32_t(b)) || ((to & 1) && uint32_t(a) > uint32_t(b));
        if (trap) RaiseException(EXC_PROGRAM, 0x00020000u);
        break;
    }
    case 8: case 520: { // subfc / subfco
        uint64_t r = uint64_t(~gpr[ra]) + uint64_t(gpr[rb]) + 1ull;
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 10: case 522: { // addc / addco
        uint64_t r = uint64_t(gpr[ra]) + uint64_t(gpr[rb]);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 11: { // mulhwu
        uint64_t r = uint64_t(gpr[ra]) * uint64_t(gpr[rb]);
        gpr[rd] = uint32_t(r >> 32);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 19: gpr[rd] = cr; break; // mfcr
    case 20: { // lwarx
        uint32_t ea = ra0() + gpr[rb];
        uint32_t pa = 0;
        if (Translate(ea, false, false, pa)) gpr[rd] = LoadReserve(pa);
        break;
    }
    case 23: case 55: { // lwzx / lwzux
        uint32_t ea = ra0() + gpr[rb];
        uint32_t v = 0;
        if (Read32(ea, v)) { gpr[rd] = v; if (xo == 55) gpr[ra] = ea; }
        break;
    }
    case 24: { // slw
        uint32_t sh = gpr[rb] & 63u;
        gpr[ra] = (sh < 32u) ? (gpr[rd] << sh) : 0u;
        if (rc) UpdateCR0(gpr[ra]);
        break;
    }
    case 26: { // cntlzw
        uint32_t v = gpr[rd];
        gpr[ra] = v ? uint32_t(__builtin_clz(v)) : 32u;
        if (rc) UpdateCR0(gpr[ra]);
        break;
    }
    case 28: gpr[ra] = gpr[rd] & gpr[rb]; if (rc) UpdateCR0(gpr[ra]); break; // and
    case 32: UpdateCRFieldU((insn >> 23) & 7u, gpr[ra], gpr[rb]); break; // cmpl
    case 40: case 552: gpr[rd] = gpr[rb] - gpr[ra]; if (rc) UpdateCR0(gpr[rd]); break; // subf
    case 982: // icbi: the interpreter always refetches; the JIT checks the affected line
        jit::NotifyIcbi(this, ra0() + gpr[rb]);
        break;
    case 54: case 86: case 246: case 278: case 470: case 598: case 854: case 566:
        // dcbst, dcbf, dcbtst, dcbt, dcbi, icbi, sync, eieio, tlbsync
        break;
    case 306: // tlbie
        jit::NotifyTlbie(this, gpr[rb]);
        MmuChanged();
        break;
    case 60: gpr[ra] = gpr[rd] & ~gpr[rb]; if (rc) UpdateCR0(gpr[ra]); break; // andc
    case 75: { // mulhw
        int64_t r = int64_t(int32_t(gpr[ra])) * int64_t(int32_t(gpr[rb]));
        gpr[rd] = uint32_t(uint64_t(r) >> 32);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 83: gpr[rd] = msr; break; // mfmsr
    case 87: case 119: { // lbzx / lbzux
        uint32_t ea = ra0() + gpr[rb];
        uint8_t v = 0;
        if (Read8(ea, v)) { gpr[rd] = v; if (xo == 119) gpr[ra] = ea; }
        break;
    }
    case 104: case 616: gpr[rd] = uint32_t(-int32_t(gpr[ra])); if (rc) UpdateCR0(gpr[rd]); break; // neg
    case 124: gpr[ra] = ~(gpr[rd] | gpr[rb]); if (rc) UpdateCR0(gpr[ra]); break; // nor
    case 136: case 648: { // subfe
        uint64_t r = uint64_t(~gpr[ra]) + uint64_t(gpr[rb]) + (ca ? 1ull : 0ull);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 138: case 650: { // adde
        uint64_t r = uint64_t(gpr[ra]) + uint64_t(gpr[rb]) + (ca ? 1ull : 0ull);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 144: { // mtcrf
        uint32_t crm = (insn >> 12) & 0xFFu;
        uint32_t mask = 0;
        for (int i = 0; i < 8; i++)
            if (crm & (1u << i)) mask |= (0xFu << (i * 4));
        cr = (cr & ~mask) | (gpr[rd] & mask);
        break;
    }
    case 146: // mtmsr
        msr = gpr[rd];
        FlushTlb();
        break;
    case 150: { // stwcx.
        uint32_t ea = ra0() + gpr[rb];
        uint32_t c = (xer & 0x80000000u) ? 1u : 0u;
        uint32_t pa = 0;
        if (Translate(ea, false, true, pa)) {
            if (StoreConditional(pa, gpr[rd])) c |= 2u; // EQ = stored
            cr = (cr & 0x0FFFFFFFu) | (c << 28);
        }
        break;
    }
    case 151: case 183: { // stwx / stwux
        uint32_t ea = ra0() + gpr[rb];
        if (Write32(ea, gpr[rd]) && xo == 183) gpr[ra] = ea;
        break;
    }
    case 200: case 712: { // subfze
        uint64_t r = uint64_t(~gpr[ra]) + (ca ? 1ull : 0ull);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 202: case 714: { // addze
        uint64_t r = uint64_t(gpr[ra]) + (ca ? 1ull : 0ull);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 210: sr[ra & 15u] = gpr[rd]; MmuChanged(); break; // mtsr
    case 215: case 247: { // stbx / stbux
        uint32_t ea = ra0() + gpr[rb];
        if (Write8(ea, uint8_t(gpr[rd])) && xo == 247) gpr[ra] = ea;
        break;
    }
    case 232: case 744: { // subfme
        uint64_t r = uint64_t(~gpr[ra]) + 0xFFFFFFFFull + (ca ? 1ull : 0ull);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 234: case 746: { // addme
        uint64_t r = uint64_t(gpr[ra]) + 0xFFFFFFFFull + (ca ? 1ull : 0ull);
        gpr[rd] = uint32_t(r); setCA((r >> 32) != 0);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 235: case 747: // mullw
        gpr[rd] = gpr[ra] * gpr[rb];
        if (rc) UpdateCR0(gpr[rd]);
        break;
    case 242: sr[gpr[rb] >> 28] = gpr[rd]; MmuChanged(); break; // mtsrin
    case 266: case 778: // add
        gpr[rd] = gpr[ra] + gpr[rb];
        if (rc) UpdateCR0(gpr[rd]);
        break;
    case 279: case 311: { // lhzx / lhzux
        uint32_t ea = ra0() + gpr[rb];
        uint16_t v = 0;
        if (Read16(ea, v)) { gpr[rd] = v; if (xo == 311) gpr[ra] = ea; }
        break;
    }
    case 284: gpr[ra] = ~(gpr[rd] ^ gpr[rb]); if (rc) UpdateCR0(gpr[ra]); break; // eqv
    case 316: gpr[ra] = gpr[rd] ^ gpr[rb]; if (rc) UpdateCR0(gpr[ra]); break; // xor
    case 339: { // mfspr
        uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        gpr[rd] = ReadSpr(spr);
        break;
    }
    case 343: case 375: { // lhax / lhaux
        uint32_t ea = ra0() + gpr[rb];
        uint16_t v = 0;
        if (Read16(ea, v)) { gpr[rd] = uint32_t(int32_t(int16_t(v))); if (xo == 375) gpr[ra] = ea; }
        break;
    }
    case 371: { // mftb
        uint32_t tbr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        uint64_t t = ReadTimeBase();
        gpr[rd] = (tbr == 269) ? uint32_t(t >> 32) : uint32_t(t & 0xFFFFFFFFu);
        break;
    }
    case 407: case 439: { // sthx / sthux
        uint32_t ea = ra0() + gpr[rb];
        if (Write16(ea, uint16_t(gpr[rd])) && xo == 439) gpr[ra] = ea;
        break;
    }
    case 412: gpr[ra] = gpr[rd] | ~gpr[rb]; if (rc) UpdateCR0(gpr[ra]); break; // orc
    case 444: gpr[ra] = gpr[rd] | gpr[rb]; if (rc) UpdateCR0(gpr[ra]); break;  // or
    case 459: case 971: { // divwu
        gpr[rd] = gpr[rb] ? (gpr[ra] / gpr[rb]) : 0u;
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 467: { // mtspr
        uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        WriteSpr(spr, gpr[rd]);
        break;
    }
    case 476: gpr[ra] = ~(gpr[rd] & gpr[rb]); if (rc) UpdateCR0(gpr[ra]); break; // nand
    case 491: case 1003: { // divw
        int32_t a = int32_t(gpr[ra]), b = int32_t(gpr[rb]);
        if (b == 0 || (a == INT32_MIN && b == -1)) gpr[rd] = 0;
        else gpr[rd] = uint32_t(a / b);
        if (rc) UpdateCR0(gpr[rd]);
        break;
    }
    case 512: { // mcrxr
        uint32_t bf = (insn >> 23) & 7u;
        uint32_t sh = (7u - bf) * 4u;
        cr = (cr & ~(0xFu << sh)) | ((xer >> 28) << sh);
        xer &= 0x0FFFFFFFu;
        break;
    }
    case 534: { // lwbrx
        uint32_t ea = ra0() + gpr[rb];
        uint32_t v = 0;
        if (Read32(ea, v)) gpr[rd] = bswap32(v);
        break;
    }
    case 535: case 567: { // lfsx / lfsux
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + gpr[rb];
        uint32_t v = 0;
        if (Read32(ea, v)) { double d = double(u32ToF32(v)); fpr[rd] = d; ps1[rd] = d; if (xo == 567) gpr[ra] = ea; }
        break;
    }
    case 536: { // srw
        uint32_t sh = gpr[rb] & 63u;
        gpr[ra] = (sh < 32u) ? (gpr[rd] >> sh) : 0u;
        if (rc) UpdateCR0(gpr[ra]);
        break;
    }
    case 595: gpr[rd] = sr[ra & 15u]; break; // mfsr
    case 597: { // lswi
        uint32_t ea = ra0();
        uint32_t nb = rb ? rb : 32u;
        uint32_t r = rd;
        for (uint32_t i = 0; i < nb; i++) {
            uint8_t b = 0;
            if (!Read8(ea + i, b)) break;
            uint32_t sh = (3u - (i & 3u)) * 8u;
            if ((i & 3u) == 0) gpr[r] = 0;
            gpr[r] |= uint32_t(b) << sh;
            if ((i & 3u) == 3u) r = (r + 1u) & 31u;
        }
        break;
    }
    case 599: case 631: { // lfdx / lfdux
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + gpr[rb];
        uint64_t v = 0;
        if (Read64(ea, v)) { fpr[rd] = u64ToF64(v); if (xo == 631) gpr[ra] = ea; }
        break;
    }
    case 659: gpr[rd] = sr[gpr[rb] >> 28]; break; // mfsrin
    case 662: { // stwbrx
        uint32_t ea = ra0() + gpr[rb];
        Write32(ea, bswap32(gpr[rd]));
        break;
    }
    case 663: case 695: { // stfsx / stfsux
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + gpr[rb];
        if (Write32(ea, f32ToU32(float(fpr[rd]))) && xo == 695) gpr[ra] = ea;
        break;
    }
    case 725: { // stswi
        uint32_t ea = ra0();
        uint32_t nb = rb ? rb : 32u;
        uint32_t r = rd;
        for (uint32_t i = 0; i < nb; i++) {
            uint32_t sh = (3u - (i & 3u)) * 8u;
            if (!Write8(ea + i, uint8_t(gpr[r] >> sh))) break;
            if ((i & 3u) == 3u) r = (r + 1u) & 31u;
        }
        break;
    }
    case 727: case 759: { // stfdx / stfdux
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + gpr[rb];
        if (Write64(ea, f64ToU64(fpr[rd])) && xo == 759) gpr[ra] = ea;
        break;
    }
    case 790: { // lhbrx
        uint32_t ea = ra0() + gpr[rb];
        uint16_t v = 0;
        if (Read16(ea, v)) gpr[rd] = bswap16(v);
        break;
    }
    case 792: { // sraw
        int32_t v = int32_t(gpr[rd]);
        uint32_t sh = gpr[rb] & 63u;
        if (sh == 0) { gpr[ra] = uint32_t(v); setCA(false); }
        else if (sh < 32u) {
            gpr[ra] = uint32_t(v >> sh);
            setCA(v < 0 && (uint32_t(v) & ((1u << sh) - 1u)) != 0);
        } else {
            gpr[ra] = (v < 0) ? 0xFFFFFFFFu : 0u;
            setCA(v < 0);
        }
        if (rc) UpdateCR0(gpr[ra]);
        break;
    }
    case 824: { // srawi
        int32_t v = int32_t(gpr[rd]);
        uint32_t sh = rb;
        if (sh == 0) { gpr[ra] = uint32_t(v); setCA(false); }
        else {
            gpr[ra] = uint32_t(v >> sh);
            setCA(v < 0 && (uint32_t(v) & ((1u << sh) - 1u)) != 0);
        }
        if (rc) UpdateCR0(gpr[ra]);
        break;
    }
    case 918: { // sthbrx
        uint32_t ea = ra0() + gpr[rb];
        Write16(ea, bswap16(uint16_t(gpr[rd])));
        break;
    }
    case 922: gpr[ra] = uint32_t(int32_t(int16_t(gpr[rd]))); if (rc) UpdateCR0(gpr[ra]); break; // extsh
    case 954: gpr[ra] = uint32_t(int32_t(int8_t(gpr[rd])));  if (rc) UpdateCR0(gpr[ra]); break; // extsb
    case 983: { // stfiwx (store low 32 bits of FPR as integer word)
        if (!(msr & MSR_FP)) { RaiseException(EXC_FPU); break; }
        uint32_t ea = ra0() + gpr[rb];
        Write32(ea, uint32_t(f64ToU64(fpr[rd]) & 0xFFFFFFFFu));
        break;
    }
    case 1014: { // dcbz (zero 32-byte cache line!)
        uint32_t ea = (ra0() + gpr[rb]) & ~31u;
        for (uint32_t i = 0; i < 32; i += 4) {
            if (!Write32(ea + i, 0)) break;
        }
        break;
    }
    default:
        std::printf("[PPC%u] Unhandled op31 xo=%u (insn=0x%08x) at PC=0x%08x\n", coreId_, xo, insn, pc);
        RaiseException(EXC_PROGRAM, 0x00080000u);
        break;
    }
}

} // namespace espresso
