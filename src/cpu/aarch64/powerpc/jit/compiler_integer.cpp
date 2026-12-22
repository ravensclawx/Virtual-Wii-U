#include "debug/switches.h"
#include "cpu/aarch64/powerpc/jit/compiler.h"

namespace espresso {
namespace jit {
namespace detail {

static bool StackPage() { static const bool on = !(debug::Value("jit.stackpage") && debug::Value("jit.stackpage")[0] == '0'); return on; }

void Compiler::SnapSlow(Slow& sl, int thunk, int valReg) {
    sl.thunk = thunk; sl.pc = curPc; sl.idx = idx; sl.valReg = valReg;
    sl.dirty = dirty;
    std::memcpy(sl.guest, guestOf, sizeof(guestOf));
}

void Compiler::EmitRead(uint32_t size, int dst, bool viaStack) {
    Slow sl{};
    sl.dst = dst;
    if (viaStack && size <= 4u && StackPage()) {
        // An access through r1 is nearly always in the page the last one was in: one compare
        // against the page held in x5, and the load needs no table lookup first. A miss looks
        // the page up out of line (see the slow paths) and comes back to the load.
        e.eorx(16, 1, 5);
        e.cmpix(16, 0x1000u - size);
        sl.stack = 1; sl.size = uint8_t(size);
        sl.stackSite = e.p;
        e.bcond(HI);
        sl.stackGo = e.p;
        switch (size) {
        case 1: e.ldrb_x(dst, 4, 1); break;
        case 2: e.ldrh_x(0, 4, 1); e.rev16(dst, 0); break;
        default: e.ldr_x(0, 4, 1); e.rev(dst, 0); break;
        }
        sl.back = e.p;
        sl.nSites = 0;
        SnapSlow(sl, size == 1 ? T_R8 : size == 2 ? T_R16 : T_R32, -1);
        slows.push_back(sl);
        return;
    }
    e.ubfx(16, 1, 12, 10);
    e.addx(16, 21, 16, 5);
    e.ldr(17, 16, 0);
    if (size > 1) { e.addi(0, 1, size - 1u); e.cmp_lsr(17, 0, 12); } // the last byte's page: an access that crosses misses
    else e.cmp_lsr(17, 1, 12);
    sl.sites[0] = e.p; sl.nSites = 1;
    e.bcond(NE);
    e.ldrx(17, 16, 8);
    switch (size) {
    case 1: e.ldrb_x(dst, 17, 1); break;
    case 2: e.ldrh_x(0, 17, 1); e.rev16(dst, 0); break;
    case 4: e.ldr_x(0, 17, 1); e.rev(dst, 0); break;
    default: e.ldrx_x(0, 17, 1); e.revx(0, 0); break;
    }
    sl.back = e.p;
    SnapSlow(sl, size == 1 ? T_R8 : size == 2 ? T_R16 : size == 4 ? T_R32 : T_R64, -1);
    slows.push_back(sl);
}

void Compiler::EmitWrite(uint32_t size, int v, bool viaStack) {
    Slow sl{};
    e.ldr(16, 7, 0);
    sl.sites[0] = e.p;
    e.cbnz(16);
    if (viaStack && size <= 4u && StackPage()) {
        e.eorx(16, 1, 5);
        e.cmpix(16, 0x1000u - size);
        sl.stack = 2; sl.size = uint8_t(size);
        sl.stackSite = e.p;
        e.bcond(HI);
        sl.stackGo = e.p;
        switch (size) {
        case 1: e.strb_x(v, 4, 1); break;
        case 2: e.rev16(0, v); e.strh_x(0, 4, 1); break;
        default: e.rev(0, v); e.str_x(0, 4, 1); break;
        }
        sl.back = e.p;
        sl.nSites = 1;
        SnapSlow(sl, size == 1 ? T_W8 : size == 2 ? T_W16 : T_W32, v);
        slows.push_back(sl);
        return;
    }
    e.ubfx(16, 1, 12, 10);
    e.addx(16, 21, 16, 5);
    e.ldr(17, 16, 4);
    if (size > 1) { e.addi(0, 1, size - 1u); e.cmp_lsr(17, 0, 12); } // the last byte's page: an access that crosses misses
    else e.cmp_lsr(17, 1, 12);
    sl.sites[1] = e.p; sl.nSites = 2;
    e.bcond(NE);
    e.ldrx(17, 16, 16);
    switch (size) {
    case 1: e.strb_x(v, 17, 1); break;
    case 2: e.rev16(0, v); e.strh_x(0, 17, 1); break;
    case 4: e.rev(0, v); e.str_x(0, 17, 1); break;
    default: e.revx(0, v); e.strx_x(0, 17, 1); break;
    }
    sl.back = e.p;
    SnapSlow(sl, size == 1 ? T_W8 : size == 2 ? T_W16 : size == 4 ? T_W32 : T_W64, v);
    slows.push_back(sl);
}

void Compiler::FailExit() {
    Slow sl{};
    sl.sites[0] = e.p; sl.nSites = 1;
    e.cbnzx(1);
    sl.failOnly = true;
    SnapSlow(sl, 0, -1);
    slows.push_back(sl);
}

void Compiler::MultiWord(uint32_t insn, uint32_t rd, uint32_t ra, int32_t simm, bool load) {
    uint32_t bytes = (32u - rd) * 4u;
    Slow sl{};
    EaD(ra, simm);
    SnapSlow(sl, T_FB, -1);
    sl.interpInsn = insn;
    if (!load) {
        e.ldr(16, 7, 0);
        sl.sites[sl.nSites++] = e.p;
        e.cbnz(16);
    }
    e.ubfx(16, 1, 12, 10);
    e.addx(16, 21, 16, 5);
    e.ldr(17, 16, load ? 0 : 4);
    e.addi(0, 1, bytes - 1u);
    e.cmp_lsr(17, 0, 12);
    sl.sites[sl.nSites++] = e.p;
    e.bcond(NE);
    e.ldrx(17, 16, load ? 8 : 16);
    e.addx_uxtw(17, 17, 1);
    for (uint32_t r = rd; r < 32; r++) {
        uint32_t off = (r - rd) * 4u;
        int h = hostOf[r];
        if (load) {
            e.ldr(0, 17, off);
            if (h >= 0) { e.rev(h, 0); dirty |= 1u << h; }
            else { e.rev(0, 0); e.str(0, 19, r * 4u); }
        } else {
            if (h >= 0) e.rev(0, h);
            else { e.ldr(0, 19, r * 4u); e.rev(0, 0); }
            e.str(0, 17, off);
        }
    }
    sl.back = e.p;
    slows.push_back(sl);
}

void Compiler::StringWords(uint32_t insn, uint32_t rd, uint32_t ra, uint32_t nb, bool load) {
    Slow sl{};
    EaD(ra, 0);
    SnapSlow(sl, T_FB, -1);
    sl.interpInsn = insn;
    if (!load) {
        e.ldr(16, 7, 0);
        sl.sites[sl.nSites++] = e.p;
        e.cbnz(16);
    }
    e.ubfx(16, 1, 12, 10);
    e.addx(16, 21, 16, 5);
    e.ldr(17, 16, load ? 0 : 4);
    e.addi(0, 1, nb - 1u);
    e.cmp_lsr(17, 0, 12);
    sl.sites[sl.nSites++] = e.p;
    e.bcond(NE);
    e.ldrx(17, 16, load ? 8 : 16);
    e.addx_uxtw(17, 17, 1);
    for (uint32_t off = 0; off < nb; off += 4u) {
        uint32_t r = (rd + off / 4u) & 31u;
        uint32_t k = std::min(4u, nb - off);
        int h = hostOf[r];
        if (load) {
            if (k == 4u) { e.ldr(0, 17, off); e.rev(0, 0); }
            else {
                e.ldrb(0, 17, off); e.lsl(0, 0, 24);
                for (uint32_t j = 1; j < k; j++) { e.ldrb(16, 17, off + j); e.orr(0, 0, 16, 24u - 8u * j); }
            }
            if (h >= 0) { e.mov(h, 0); dirty |= 1u << h; }
            else e.str(0, 19, r * 4u);
        } else {
            int v = h;
            if (v < 0) { e.ldr(2, 19, r * 4u); v = 2; }
            if (k == 4u) { e.rev(0, v); e.str(0, 17, off); }
            else for (uint32_t j = 0; j < k; j++) { e.lsr(16, v, 24u - 8u * j); e.strb(16, 17, off + j); }
        }
    }
    sl.back = e.p;
    slows.push_back(sl);
}

void Compiler::Dcbz(uint32_t ra, uint32_t rb) {
    Slow sl{};
    EaX(ra, rb);
    e.andImm(1, 1, 0xFFFFFFE0u);
    e.ldr(16, 7, 0);
    sl.sites[0] = e.p;
    e.cbnz(16);
    e.ubfx(16, 1, 12, 10);
    e.addx(16, 21, 16, 5);
    e.ldr(17, 16, 4);
    e.cmp_lsr(17, 1, 12);
    sl.sites[1] = e.p; sl.nSites = 2;
    e.bcond(NE);
    e.ldrx(17, 16, 16);
    e.addx_uxtw(17, 17, 1);
    e.stp(31, 31, 17, 0);
    e.stp(31, 31, 17, 16);
    sl.back = e.p;
    SnapSlow(sl, T_DCBZ, -1);
    slows.push_back(sl);
}

void Compiler::TimeBase() {
    e.ldr(16, 19, GOFF(jitMark));
    e.sub(16, 16, 20);
    e.subi(16, 16, (n - idx) + 1u);
    if (s.tbDiv > 1u) {
        e.ldr(17, 19, GOFF(tbFrac));
        e.add(16, 16, 17);
        e.movi(17, s.tbDiv);
        e.udiv(16, 16, 17);
    }
    e.ldrx(17, 19, GOFF(tb));
    e.addx(16, 17, 16);
    // All three Espresso cores share one 62.15625 MHz timebase clock: keep mftb
    // causally monotonic across cores even inside a parallel PpcWorkers slice.
    e.ldrx(17, 19, GOFF(sharedTb));
    e.cbzx(17, 4);
    e.ldumaxal(16, 17, 17);
    e.cmpx(17, 16);
    e.cselx(16, 17, 16, a64::HI);
    flagsField = -1;
}

void Compiler::MsrChange(uint32_t insn) {
    FlushAll();
    Forget();
    e.movi(1, insn);
    e.movi(2, curPc);
    e.blto(s.thunk[T_FBM]);
    Budget();
    uint32_t* site = e.p;
    e.cbnz(0);
    e.ldrx(21, 19, GOFF(jitTlb));
    e.ldr(0, 19, GOFF(pc));
    DispatchInline();
    Patch19(site, e.p);
    e.bto(s.exit);
}

void Compiler::EaD(uint32_t ra, int32_t simm) {
    if (ra) e.addImm(1, R(int(ra)), simm);
    else e.movi(1, uint32_t(simm));
}

void Compiler::EaX(uint32_t ra, uint32_t rb) {
    int b = R(int(rb));
    if (ra) e.add(1, R(int(ra)), b);
    else e.mov(1, b);
}

void Compiler::Update(uint32_t ra, bool indexed, uint32_t rb, int32_t simm) {
    int a = R(int(ra));
    if (indexed) e.add(a, a, R(int(rb)));
    else e.addImm(a, a, simm);
    Dirty(int(ra));
}

bool Compiler::Load(uint32_t rd, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, uint32_t size, bool sext, bool update) {
    if (update && (ra == 0 || ra == rd)) return false;
    if (indexed) EaX(ra, rb); else EaD(ra, simm);
    int d = WNoDirty(int(rd));
    // Straight into the target register, unless that is the index the update still needs.
    const bool viaW0 = sext || (update && indexed && rd == rb);
    const bool viaStack = !indexed && ra == 1u;
    if (viaW0) EmitRead(size, 0, viaStack); else EmitRead(size, d, viaStack);
    if (update) Update(ra, indexed, rb, simm);
    if (sext) e.sxth(d, 0); else if (viaW0) e.mov(d, 0);
    Dirty(int(rd));
    return true;
}

bool Compiler::Store(uint32_t rs, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, uint32_t size, bool update) {
    if (update && ra == 0) return false;
    int v = R(int(rs));
    if (indexed) EaX(ra, rb); else EaD(ra, simm);
    EmitWrite(size, v, !indexed && ra == 1u);
    if (update) Update(ra, indexed, rb, simm);
    return true;
}

bool Compiler::Op31(uint32_t insn) {
    const uint32_t xo = (insn >> 1) & 1023u;
    const uint32_t rd = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, rb = (insn >> 11) & 31u;
    const bool rc = (insn & 1u) != 0;
    // rd = f(ra, rb) forms that the interpreter accepts with and without OE
    switch (xo & ~0x200u) {
    case 8: { int a = R(ra), b = R(rb), d = W(rd); e.subs(d, b, a); SetCA(); if (rc) CR0(d); return true; }   // subfc
    case 10: { int a = R(ra), b = R(rb), d = W(rd); e.adds(d, a, b); SetCA(); if (rc) CR0(d); return true; }  // addc
    case 40: { int a = R(ra), b = R(rb), d = W(rd); e.sub(d, b, a); if (rc) CR0(d); return true; }            // subf
    case 104: { int a = R(ra), d = W(rd); e.neg(d, a); if (rc) CR0(d); return true; }                         // neg
    case 136: { int a = R(ra), b = R(rb); CarryIn(); int d = W(rd); e.sbcs(d, b, a); SetCA(); if (rc) CR0(d); return true; } // subfe
    case 138: { int a = R(ra), b = R(rb); CarryIn(); int d = W(rd); e.adcs(d, a, b); SetCA(); if (rc) CR0(d); return true; } // adde
    case 200: { int a = R(ra); CarryIn(); int d = W(rd); e.sbcs(d, ZR, a); SetCA(); if (rc) CR0(d); return true; }           // subfze
    case 202: { int a = R(ra); CarryIn(); int d = W(rd); e.adcs(d, a, ZR); SetCA(); if (rc) CR0(d); return true; }           // addze
    case 232: { int a = R(ra); CarryIn(); int d = W(rd); e.movn(17, 0); e.sbcs(d, 17, a); SetCA(); if (rc) CR0(d); return true; } // subfme
    case 234: { int a = R(ra); CarryIn(); int d = W(rd); e.movn(17, 0); e.adcs(d, a, 17); SetCA(); if (rc) CR0(d); return true; } // addme
    case 235: { int a = R(ra), b = R(rb), d = W(rd); e.mul(d, a, b); if (rc) CR0(d); return true; }           // mullw
    case 266: { int a = R(ra), b = R(rb), d = W(rd); e.add(d, a, b); if (rc) CR0(d); return true; }           // add
    case 459: { int a = R(ra), b = R(rb), d = W(rd); e.udiv(d, a, b); if (rc) CR0(d); return true; }          // divwu
    case 491: { // divw: 0 on divide by zero and on INT_MIN / -1
        int a = R(ra), b = R(rb), d = W(rd);
        e.sdiv(16, a, b);
        e.movi(17, 0x80000000u);
        e.cmp(a, 17);
        e.ccmni(b, 1, 0, EQ);
        e.csel(d, ZR, 16, EQ);
        if (rc) CR0(d);
        return true;
    }
    default: break;
    }
    switch (xo) {
    case 0:  { int a = R(ra), b = R(rb); e.cmp(a, b); SetCRFromFlags((insn >> 23) & 7u, false); return true; } // cmp
    case 32: { int a = R(ra), b = R(rb); e.cmp(a, b); SetCRFromFlags((insn >> 23) & 7u, true); return true; }  // cmpl
    case 11: { int a = R(ra), b = R(rb), d = W(rd); e.umull(16, a, b); e.lsrx(d, 16, 32); if (rc) CR0(d); return true; } // mulhwu
    case 75: { int a = R(ra), b = R(rb), d = W(rd); e.smull(16, a, b); e.lsrx(d, 16, 32); if (rc) CR0(d); return true; } // mulhw
    case 19: { int c = R(G_CR), d = W(rd); e.mov(d, c); return true; } // mfcr
    case 144: { // mtcrf
        uint32_t crm = (insn >> 12) & 0xFFu, mask = 0;
        for (int i = 0; i < 8; i++) if (crm & (1u << i)) mask |= 0xFu << (i * 4);
        int v = R(rd);
        if (mask == 0xFFFFFFFFu) { int c = W(G_CR); e.mov(c, v); return true; }
        int c = R(G_CR);
        e.movi(16, mask);
        e.and_(17, v, 16);
        e.bic(c, c, 16);
        e.orr(c, c, 17);
        Dirty(G_CR);
        return true;
    }
    case 24: { int v = R(rd), b = R(rb), a = W(ra); e.lslvx(16, v, b); e.mov(a, 16); if (rc) CR0(a); return true; } // slw
    case 536: { int v = R(rd), b = R(rb), a = W(ra); e.mov(16, v); e.lsrvx(16, 16, b); e.mov(a, 16); if (rc) CR0(a); return true; } // srw
    case 792: { // sraw
        int v = R(rd), b = R(rb), a = W(ra);
        e.sxtw(16, v);
        e.asrvx(17, 16, b);
        e.lslvx(0, 17, b);
        e.cmpx(0, 16);
        e.cset(0, NE);
        e.and_lsr(0, 0, 16, 31);
        e.mov(a, 17);
        int x = R(G_XER);
        e.bfi(x, 0, 29, 1);
        Dirty(G_XER);
        if (rc) CR0(a);
        return true;
    }
    case 824: { // srawi
        uint32_t sh = rb;
        int v = R(rd), a = W(ra), x = R(G_XER);
        if (sh == 0) {
            if (a != v) e.mov(a, v);
            e.andImm(x, x, ~0x20000000u);
        } else {
            e.tstImm(v, (1u << sh) - 1u);
            e.cset(16, NE);
            e.and_lsr(16, 16, v, 31);
            e.asr(a, v, sh);
            e.bfi(x, 16, 29, 1);
        }
        Dirty(G_XER);
        if (rc) CR0(a);
        return true;
    }
    case 26:  { int v = R(rd), a = W(ra); e.clz(a, v); if (rc) CR0(a); return true; }  // cntlzw
    case 922: { int v = R(rd), a = W(ra); e.sxth(a, v); if (rc) CR0(a); return true; } // extsh
    case 954: { int v = R(rd), a = W(ra); e.sxtb(a, v); if (rc) CR0(a); return true; } // extsb
    case 28:  { int v = R(rd), b = R(rb), a = W(ra); e.and_(a, v, b); if (rc) CR0(a); return true; }
    case 60:  { int v = R(rd), b = R(rb), a = W(ra); e.bic(a, v, b); if (rc) CR0(a); return true; }
    case 124: { int v = R(rd), b = R(rb), a = W(ra); e.orr(a, v, b); e.mvn(a, a); if (rc) CR0(a); return true; }
    case 284: { int v = R(rd), b = R(rb), a = W(ra); e.eon(a, v, b); if (rc) CR0(a); return true; }
    case 316: { int v = R(rd), b = R(rb), a = W(ra); e.eor(a, v, b); if (rc) CR0(a); return true; }
    case 412: { int v = R(rd), b = R(rb), a = W(ra); e.orn(a, v, b); if (rc) CR0(a); return true; }
    case 444: { // or (mr when rs == rb)
        int v = R(rd), b = R(rb), a = W(ra);
        if (rd == rb) { if (a != v) e.mov(a, v); } else e.orr(a, v, b);
        if (rc) CR0(a);
        return true;
    }
    case 476: { int v = R(rd), b = R(rb), a = W(ra); e.and_(a, v, b); e.mvn(a, a); if (rc) CR0(a); return true; }
    // loads / stores
    case 23:  return Load(rd, ra, true, rb, 0, 4, false, false);
    case 55:  return Load(rd, ra, true, rb, 0, 4, false, true);
    case 87:  return Load(rd, ra, true, rb, 0, 1, false, false);
    case 119: return Load(rd, ra, true, rb, 0, 1, false, true);
    case 279: return Load(rd, ra, true, rb, 0, 2, false, false);
    case 311: return Load(rd, ra, true, rb, 0, 2, false, true);
    case 343: return Load(rd, ra, true, rb, 0, 2, true, false);
    case 375: return Load(rd, ra, true, rb, 0, 2, true, true);
    case 151: return Store(rd, ra, true, rb, 0, 4, false);
    case 183: return Store(rd, ra, true, rb, 0, 4, true);
    case 215: return Store(rd, ra, true, rb, 0, 1, false);
    case 247: return Store(rd, ra, true, rb, 0, 1, true);
    case 407: return Store(rd, ra, true, rb, 0, 2, false);
    case 439: return Store(rd, ra, true, rb, 0, 2, true);
    case 534: { // lwbrx
        EaX(ra, rb);
        int d = WNoDirty(int(rd));
        EmitRead(4);
        e.rev(d, 0);
        Dirty(int(rd));
        return true;
    }
    case 790: { // lhbrx
        EaX(ra, rb);
        int d = WNoDirty(int(rd));
        EmitRead(2);
        e.rev16(d, 0);
        Dirty(int(rd));
        return true;
    }
    case 662: { // stwbrx
        int v = R(int(rd));
        e.rev(2, v);
        EaX(ra, rb);
        EmitWrite(4, 2);
        return true;
    }
    case 918: { // sthbrx
        int v = R(int(rd));
        e.rev16(2, v);
        e.andImm(2, 2, 0xFFFFu);
        EaX(ra, rb);
        EmitWrite(2, 2);
        return true;
    }
    case 535: return fpOn && FpLoad(rd, ra, true, rb, 0, false, false);
    case 567: return fpOn && FpLoad(rd, ra, true, rb, 0, false, true);
    case 599: return fpOn && FpLoad(rd, ra, true, rb, 0, true, false);
    case 631: return fpOn && FpLoad(rd, ra, true, rb, 0, true, true);
    case 663: return fpOn && FpStore(rd, ra, true, rb, 0, 0, false);
    case 695: return fpOn && FpStore(rd, ra, true, rb, 0, 0, true);
    case 727: return fpOn && FpStore(rd, ra, true, rb, 0, 1, false);
    case 759: return fpOn && FpStore(rd, ra, true, rb, 0, 1, true);
    case 983: return fpOn && FpStore(rd, ra, true, rb, 0, 2, false);
    // cache / sync hints: nothing to do (icbi and tlbie stay in the interpreter)
    case 54: case 86: case 246: case 278: case 470: case 598: case 854: case 566:
        return true;
    case 83: { int d = W(rd); e.ldr(d, 19, GOFF(msr)); return true; } // mfmsr
    case 1014: Dcbz(ra, rb); return true;
    case 597: StringWords(insn, rd, ra, rb ? rb : 32u, true); return true;
    case 725: StringWords(insn, rd, ra, rb ? rb : 32u, false); return true;
    case 371: { // mftb
        uint32_t tbr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        TimeBase();
        int d = W(rd);
        if (tbr == 269) e.lsrx(d, 16, 32); else e.mov(d, 16);
        return true;
    }
    case 20: { // lwarx
        EaX(ra, rb);
        int d = WNoDirty(rd);
        e.movi(2, curPc);
        e.blto(s.thunk[T_LWARX]);
        FailExit();
        e.mov(d, 0);
        Dirty(int(rd));
        return true;
    }
    case 150: { // stwcx.
        int v = R(rd);
        EaX(ra, rb);
        int cr = R(G_CR), x = R(G_XER);
        e.movx(3, v);
        e.movi(2, curPc);
        e.blto(s.thunk[T_STWCX]);
        FailExit();
        e.lsr(16, x, 31);
        e.orr(16, 16, 0, 1);
        e.bfi(cr, 16, 28, 4);
        Dirty(G_CR);
        return true;
    }
    case 339: { // mfspr
        uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        int g = spr == 1 ? G_XER : spr == 8 ? G_LR : spr == 9 ? G_CTR : -1;
        if (g >= 0) { int v = R(g), d = W(rd); e.mov(d, v); return true; }
        if (spr == 22) { // DEC: current decrementer minus elapsed timebase ticks in this slice
            e.ldr(16, 19, GOFF(jitMark));
            e.sub(16, 16, 20);
            e.subi(16, 16, (n - idx) + 1u);
            if (s.tbDiv > 1u) {
                e.ldr(17, 19, GOFF(tbFrac));
                e.add(16, 16, 17);
                e.movi(17, s.tbDiv);
                e.udiv(16, 16, 17);
            }
            e.ldr(17, 19, GOFF(dec));
            int d = W(rd);
            e.sub(d, 17, 16);
            return true;
        }
        if (spr == 268 || spr == 269 || spr == 284 || spr == 285) {
            TimeBase();
            int d = W(rd);
            if (spr & 1u) e.lsrx(d, 16, 32); else e.mov(d, 16);
            return true;
        }
        if (spr == 905) { // UWPAR: the write-gather pipe address, "buffer not empty" always clear
            int d = W(rd);
            e.ldr(d, 19, GOFF(wpar));
            e.andImm(d, d, 0xFFFFFFFCu);
            return true;
        }
        if (spr == 904) { int d = W(rd); e.movi(d, 0); return true; } // DMA queue idle
        uint32_t off = SprOffset(spr, false);
        if (off == 0xFFFFFFFFu) return false;
        int d = W(rd);
        e.ldr(d, 19, off);
        return true;
    }
    case 467: { // mtspr
        uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        int g = spr == 1 ? G_XER : spr == 8 ? G_LR : spr == 9 ? G_CTR : -1;
        if (g >= 0) { int v = R(rd), d = W(g); e.mov(d, v); return true; }
        uint32_t off = SprOffset(spr, true);
        if (off == 0xFFFFFFFFu) return false;
        int v = R(rd);
        e.str(v, 19, off);
        return true;
    }
    default: return false;
    }
}

} // namespace detail
} // namespace jit
} // namespace espresso
