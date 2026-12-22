#include "cpu/aarch64/powerpc/jit/compiler.h"

namespace espresso {
namespace jit {
namespace detail {

bool Compiler::Branch(uint32_t bo, uint32_t bi, bool lk, int kind, uint32_t target) {
    bool uncond = (bo & 0x14u) == 0x14u;
    uint32_t* skipA = nullptr;
    uint32_t* skipB = nullptr;
    bool skipB19 = false;
    int ctrh = -1, crh = -1;
    bool useFlags = false;
    uint32_t field = bi >> 2, which = bi & 3u;
    if (!(bo & 4u)) { ctrh = R(G_CTR); Dirty(G_CTR); e.subi(ctrh, ctrh, 1); }
    if (!(bo & 0x10u)) {
        if (prevFlagsField == int(field) && which != 3u) useFlags = true;
        else crh = R(G_CR);
    }
    if (!(bo & 4u)) { skipA = e.p; if (bo & 2u) e.cbnz(ctrh); else e.cbz(ctrh); }
    if (!(bo & 0x10u)) {
        bool want = (bo & 8u) != 0;
        skipB = e.p;
        if (useFlags) {
            Cond c = which == 0 ? (prevFlagsUns ? LO : LT) : which == 1 ? (prevFlagsUns ? HI : GT) : EQ;
            e.bcond(want ? Invert(c) : c);
            skipB19 = true;
        } else {
            uint32_t bit = 31u - bi;
            if (want) e.tbz(crh, bit); else e.tbnz(crh, bit);
        }
    }
    if (kind) { ReadGuestTo(0, kind == 1 ? G_LR : G_CTR); e.andImm(0, 0, 0xFFFFFFFCu); }
    if (uncond) FlushAll(); else FlushEmit(dirty, guestOf);
    if (lk) { e.movi(16, curPc + 4u); e.str(16, 19, GOFF(lr)); }
    Budget();
    if (kind) DispatchInline(); else LinkExit(target);
    if (skipA) Patch19(skipA, e.p);
    if (skipB) { if (skipB19) Patch19(skipB, e.p); else Patch14(skipB, e.p); }
    return uncond;
}

bool Compiler::IsTimed(uint32_t insn) {
    if ((insn >> 26) != 31u) return false;
    uint32_t xo = (insn >> 1) & 1023u;
    if (xo == 371) return true;
    if (xo != 339 && xo != 467) return false;
    uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
    return spr == 22 || spr == 268 || spr == 269 || spr == 284 || spr == 285;
}

bool Compiler::Insn(uint32_t insn) {
    locked = 0;
    prevFlagsField = flagsField; prevFlagsUns = flagsUns; flagsField = -1;
    const uint32_t op = insn >> 26;
    const uint32_t rd = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, rb = (insn >> 11) & 31u;
    const int32_t  simm = int16_t(insn & 0xFFFFu);
    const uint32_t uimm = insn & 0xFFFFu;
    const bool rc = (insn & 1u) != 0;
    bool done = false;
    switch (op) {
    case 4:
        if (((insn >> 1) & 1023u) == 1014u) { Dcbz(ra, rb); done = true; }
        else done = fpOn && Op4(insn);
        break;
    case 7:  { int a = R(ra), d = W(rd); e.movi(16, uint32_t(simm)); e.mul(d, a, 16); done = true; break; }
    case 8:  { int a = R(ra), d = W(rd); e.movi(16, uint32_t(simm)); e.subs(d, 16, a); SetCA(); done = true; break; }
    case 10: {
        int a = R(ra);
        if (uimm < 4096u) e.cmpi(a, uimm); else { e.movi(16, uimm); e.cmp(a, 16); }
        SetCRFromFlags((insn >> 23) & 7u, true);
        done = true; break;
    }
    case 11: {
        int a = R(ra);
        if (simm >= 0 && simm < 4096) e.cmpi(a, uint32_t(simm));
        else if (simm < 0 && -simm < 4096) e.cmni(a, uint32_t(-simm));
        else { e.movi(16, uint32_t(simm)); e.cmp(a, 16); }
        SetCRFromFlags((insn >> 23) & 7u, false);
        done = true; break;
    }
    case 12: case 13: {
        int a = R(ra), d = W(rd);
        if (simm >= 0 && simm < 4096) e.addsi(d, a, uint32_t(simm));
        else if (simm < 0 && -simm < 4096) e.subsi(d, a, uint32_t(-simm));
        else { e.movi(16, uint32_t(simm)); e.adds(d, a, 16); }
        SetCA();
        if (op == 13) CR0(d);
        done = true; break;
    }
    case 14: case 15: {
        int32_t imm = (op == 14) ? simm : int32_t(uimm << 16);
        if (ra) { int a = R(ra), d = W(rd); e.addImm(d, a, imm); }
        else { int d = W(rd); e.movi(d, uint32_t(imm)); }
        done = true; break;
    }
    case 16: {
        int32_t bd = int32_t(int16_t(insn & 0xFFFCu));
        uint32_t target = (insn & 2u) ? uint32_t(bd) : (curPc + uint32_t(bd));
        return Branch(rd, ra, (insn & 1u) != 0, 0, target);
    }
    case 17: MsrChange(insn); return true;
    case 46: MultiWord(insn, rd, ra, simm, true); done = true; break;
    case 47: MultiWord(insn, rd, ra, simm, false); done = true; break;
    case 18: {
        int32_t li = int32_t((insn & 0x03FFFFFCu) << 6) >> 6;
        uint32_t target = (insn & 2u) ? uint32_t(li) : (curPc + uint32_t(li));
        return Branch(0x14u, 0, (insn & 1u) != 0, 0, target);
    }
    case 19: {
        uint32_t xo = (insn >> 1) & 1023u;
        if (xo == 16)  return Branch(rd, ra, (insn & 1u) != 0, 1, 0);
        if (xo == 528) return Branch(rd | 4u, ra, (insn & 1u) != 0, 2, 0);
        if (xo == 150) { done = true; break; } // isync
        if (xo == 50)  { MsrChange(insn); return true; } // rfi
        if (xo == 0) { // mcrf
            uint32_t bf = (insn >> 23) & 7u, bfa = (insn >> 18) & 7u;
            int c = R(G_CR);
            e.ubfx(16, c, (7u - bfa) * 4u, 4);
            e.bfi(c, 16, (7u - bf) * 4u, 4);
            Dirty(G_CR);
            done = true; break;
        }
        if (xo == 33 || xo == 129 || xo == 193 || xo == 225 || xo == 257 || xo == 289 || xo == 417 || xo == 449) {
            int c = R(G_CR);
            e.ubfx(16, c, 31u - ra, 1);
            e.ubfx(17, c, 31u - rb, 1);
            switch (xo) {
            case 33:  e.orr(16, 16, 17); e.mvn(16, 16); break;  // crnor
            case 129: e.bic(16, 16, 17); break;                 // crandc
            case 193: e.eor(16, 16, 17); break;                 // crxor
            case 225: e.and_(16, 16, 17); e.mvn(16, 16); break; // crnand
            case 257: e.and_(16, 16, 17); break;                // crand
            case 289: e.eon(16, 16, 17); break;                 // creqv
            case 417: e.orn(16, 16, 17); break;                 // crorc
            default:  e.orr(16, 16, 17); break;                 // cror
            }
            e.bfi(c, 16, 31u - rd, 1);
            Dirty(G_CR);
            done = true; break;
        }
        break;
    }
    case 20: { // rlwimi
        uint32_t sh = rb, mask = PpcMask((insn >> 6) & 31u, (insn >> 1) & 31u);
        int v = R(rd), a = R(ra);
        Dirty(int(ra));
        if (mask == 0xFFFFFFFFu) {
            if (sh) e.ror(a, v, 32u - sh); else if (a != v) e.mov(a, v);
        } else {
            int src = v;
            if (sh) { e.ror(16, v, 32u - sh); src = 16; }
            e.andImm(17, src, mask);
            e.andImm(a, a, ~mask);
            e.orr(a, a, 17);
        }
        if (rc) CR0(a);
        done = true; break;
    }
    case 21: { // rlwinm
        uint32_t sh = rb, mb = (insn >> 6) & 31u, me = (insn >> 1) & 31u, mask = PpcMask(mb, me);
        int v = R(rd), a = W(ra);
        if (mask == 0xFFFFFFFFu) {
            if (sh) e.ror(a, v, 32u - sh); else if (a != v) e.mov(a, v);
        } else if (sh == 0) e.andImm(a, v, mask);
        else if (mb == 0 && me == 31u - sh) e.lsl(a, v, sh);
        else if (me == 31 && mb == 32u - sh) e.lsr(a, v, 32u - sh);
        else { e.ror(16, v, 32u - sh); e.andImm(a, 16, mask); }
        if (rc) CR0(a);
        done = true; break;
    }
    case 23: { // rlwnm
        uint32_t mask = PpcMask((insn >> 6) & 31u, (insn >> 1) & 31u);
        int v = R(rd), b = R(rb), a = W(ra);
        e.neg(16, b);
        e.rorv(16, v, 16);
        e.andImm(a, 16, mask);
        if (rc) CR0(a);
        done = true; break;
    }
    case 24: { int v = R(rd), a = W(ra); e.orrImm(a, v, uimm); done = true; break; }
    case 25: { int v = R(rd), a = W(ra); e.orrImm(a, v, uimm << 16); done = true; break; }
    case 26: { int v = R(rd), a = W(ra); e.eorImm(a, v, uimm); done = true; break; }
    case 27: { int v = R(rd), a = W(ra); e.eorImm(a, v, uimm << 16); done = true; break; }
    case 28: { int v = R(rd), a = W(ra); e.andImm(a, v, uimm); CR0(a); done = true; break; }
    case 29: { int v = R(rd), a = W(ra); e.andImm(a, v, uimm << 16); CR0(a); done = true; break; }
    case 31:
        if (((insn >> 1) & 1023u) == 146u) { MsrChange(insn); return true; } // mtmsr
        done = Op31(insn);
        break;
    case 32: done = Load(rd, ra, false, 0, simm, 4, false, false); break;
    case 33: done = Load(rd, ra, false, 0, simm, 4, false, true); break;
    case 34: done = Load(rd, ra, false, 0, simm, 1, false, false); break;
    case 35: done = Load(rd, ra, false, 0, simm, 1, false, true); break;
    case 36: done = Store(rd, ra, false, 0, simm, 4, false); break;
    case 37: done = Store(rd, ra, false, 0, simm, 4, true); break;
    case 38: done = Store(rd, ra, false, 0, simm, 1, false); break;
    case 39: done = Store(rd, ra, false, 0, simm, 1, true); break;
    case 40: done = Load(rd, ra, false, 0, simm, 2, false, false); break;
    case 41: done = Load(rd, ra, false, 0, simm, 2, false, true); break;
    case 42: done = Load(rd, ra, false, 0, simm, 2, true, false); break;
    case 43: done = Load(rd, ra, false, 0, simm, 2, true, true); break;
    case 44: done = Store(rd, ra, false, 0, simm, 2, false); break;
    case 45: done = Store(rd, ra, false, 0, simm, 2, true); break;
    case 48: done = fpOn && FpLoad(rd, ra, false, 0, simm, false, false); break;
    case 49: done = fpOn && FpLoad(rd, ra, false, 0, simm, false, true); break;
    case 50: done = fpOn && FpLoad(rd, ra, false, 0, simm, true, false); break;
    case 51: done = fpOn && FpLoad(rd, ra, false, 0, simm, true, true); break;
    case 52: done = fpOn && FpStore(rd, ra, false, 0, simm, 0, false); break;
    case 53: done = fpOn && FpStore(rd, ra, false, 0, simm, 0, true); break;
    case 54: done = fpOn && FpStore(rd, ra, false, 0, simm, 1, false); break;
    case 55: done = fpOn && FpStore(rd, ra, false, 0, simm, 1, true); break;
    case 56: done = fpOn && Psq(insn, true, false); break;
    case 57: done = fpOn && Psq(insn, true, true); break;
    case 60: done = fpOn && Psq(insn, false, false); break;
    case 61: done = fpOn && Psq(insn, false, true); break;
    case 59: done = fpOn && Op59(insn); break;
    case 63: done = fpOn && Op63(insn); break;
    default: break;
    }
    if (!done) Fallback(insn, IsTimed(insn), false);
    return false;
}

uint32_t* Compiler::Run(uint32_t key) {
    uint32_t* entry = e.p;
    uint32_t* entrySite = e.p;
    e.tbnz(20, 31);
    e.subi(20, 20, n);
    if (__builtin_expect(s.countRuns, 0)) { // jit.counts: how often each block runs
        s.runCounts.push_back(0);
        e.movi64(16, uint64_t(reinterpret_cast<uintptr_t>(&s.runCounts.back())));
        e.ldr(17, 16, 0);
        e.addi(17, 17, 1);
        e.str(17, 16, 0);
    }
    bool ended = false;
    for (idx = 0; idx < n; idx++) {
        curPc = pc0 + idx * 4u;
        ended = Insn(insns[idx]);
        if (ended) { idx++; break; }
    }
    if (!ended) {
        idx = n - 1u;
        locked = 0;
        FlushAll();
        LinkExit(pc0 + n * 4u);
    }
    // Budget exit: stays next to the block (tbnz reaches +-32 KiB).
    exitStub = e.p;
    Patch14(entrySite, e.p);
    e.movi(0, pc0);
    e.bto(s.exitStorePc);
    // Everything below rarely runs: emit it in the chunk's cold half.
    uint32_t* const hotEnd = e.p;
    e.p = s.cold;
    for (Link& l : links) {
        // Existing targets can be reached directly. Only unresolved
        // links need a stub and a pending entry.
        const auto targetKey = Key64(l.target, key);
        auto target = s.blocks.find(targetKey);
        if (l.target == pc0 || (target != s.blocks.end() && BranchReaches(l.site, target->second))) {
            PatchB(l.site, l.target == pc0 ? entry : target->second);
            continue;
        }
        if (target == s.blocks.end()) s.pending.emplace(targetKey, l.site);
        uint32_t* stub = e.p;
        e.movi(0, l.target);
        e.bto(s.dispatch);
        PatchB(l.site, stub);
    }
    for (Slow& sl : slows) {
        if (sl.stack) {
            // Not the page in x5. If the address has a write entry in the table, that page
            // becomes the stack page and the access is done at its place in the block.
            Patch19(sl.stackSite, e.p);
            e.ubfx(16, 1, 12, 10);
            e.addx(16, 21, 16, 5);
            e.ldr(17, 16, 4);
            if (sl.size > 1) { e.addi(0, 1, sl.size - 1u); e.cmp_lsr(17, 0, 12); }
            else e.cmp_lsr(17, 1, 12);
            uint32_t* other = e.p;
            e.bcond(NE);
            e.ldrx(4, 16, 16);
            e.andImm(5, 1, 0xFFFFF000u);
            e.bto(sl.stackGo);
            Patch19(other, e.p);
            if (sl.stack == 1) { // a read of a page without a write entry: the read entry, as anywhere else
                e.ldr(17, 16, 0);
                if (sl.size > 1) e.cmp_lsr(17, 0, 12); else e.cmp_lsr(17, 1, 12);
                sl.sites[sl.nSites++] = e.p;
                e.bcond(NE);
                e.ldrx(17, 16, 8);
                switch (sl.size) {
                case 1: e.ldrb_x(sl.dst, 17, 1); break;
                case 2: e.ldrh_x(0, 17, 1); e.rev16(sl.dst, 0); break;
                default: e.ldr_x(0, 17, 1); e.rev(sl.dst, 0); break;
                }
                e.bto(sl.back);
            } // (a write without a write entry: the general slow path, next)
        }
        for (int i = 0; i < sl.nSites; i++) Patch19(sl.sites[i], e.p);
        if (sl.interpInsn) {
            FlushEmit(sl.dirty, sl.guest);
            e.movi(1, sl.interpInsn);
            e.movi(2, sl.pc);
            e.blto(s.thunk[T_FB]);
            uint32_t* out = e.p;
            e.cbnz(0);
            for (int h : kPool) if (sl.guest[h] >= 0) e.ldr(h, 19, GuestOff(sl.guest[h]));
            e.bto(sl.back);
            Patch19(out, e.p);
            uint32_t k2 = n - sl.idx - 1u;
            if (k2) e.addi(20, 20, k2);
            e.bto(s.exit);
            continue;
        }
        if (!sl.failOnly) {
            if (sl.valReg >= 0 && sl.valReg != 3) e.movx(3, sl.valReg);
            e.movi(2, sl.pc);
            e.blto(s.thunk[sl.thunk]);
            uint32_t* failSite = e.p;
            e.cbnzx(1);
            if (sl.dst > 0) e.mov(sl.dst, 0);
            e.bto(sl.back);
            Patch19(failSite, e.p);
        }
        FlushEmit(sl.dirty, sl.guest);
        uint32_t k = n - sl.idx - 1u;
        if (k) e.addi(20, 20, k);
        e.bto(s.exit);
    }
    for (FbExit& f : fbExits) {
        Patch19(f.site, e.p);
        uint32_t k = n - f.idx - 1u;
        if (k) e.addi(20, 20, k);
        e.bto(s.exit);
    }
    s.cold = e.p;
    e.p = hotEnd;
    return entry;
}

} // namespace detail
} // namespace jit
} // namespace espresso
