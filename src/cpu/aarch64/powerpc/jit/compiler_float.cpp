#include "cpu/aarch64/powerpc/jit/compiler.h"

namespace espresso {
namespace jit {
namespace detail {

bool Compiler::Psq(uint32_t insn, bool load, bool update) {
    uint32_t fr = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, i = (insn >> 12) & 7u;
    bool one = ((insn >> 15) & 1u) != 0;
    int32_t d = int32_t(insn & 0xFFFu);
    if (d & 0x800) d |= ~0xFFF;
    if (update && ra == 0) return false;
    uint32_t bytes = one ? 4u : 8u;
    Slow sl{};
    EaD(ra, d);
    e.movi(3, insn);
    SnapSlow(sl, T_PSQ, 3);
    e.ldr(16, 19, GOFF(gqr) + i * 4u);
    e.andImm(16, 16, load ? 0x00040000u : 0x00000004u);
    sl.sites[sl.nSites++] = e.p;
    e.cbnz(16);
    if (!load) {
        e.ldr(16, 7, 0);
        sl.sites[sl.nSites++] = e.p;
        e.cbnz(16);
        e.ubfx(16, 1, 12, 10);
        e.addx(16, 21, 16, 5);
        e.ldr(17, 16, 4);
        e.addi(0, 1, bytes - 1u);
        e.cmp_lsr(17, 0, 12);
        sl.sites[sl.nSites++] = e.p;
        e.bcond(NE);
        e.ldrx(17, 16, 16);
    } else {
        e.ubfx(16, 1, 12, 10);
        e.addx(16, 21, 16, 5);
        e.ldr(17, 16, 0);
        e.addi(0, 1, bytes - 1u);
        e.cmp_lsr(17, 0, 12);
        sl.sites[sl.nSites++] = e.p;
        e.bcond(NE);
        e.ldrx(17, 16, 8);
    }
    e.addx_uxtw(17, 17, 1);
    if (load) {
        e.ldr(0, 17, 0); e.rev(0, 0); e.fmov_sw(0, 0); e.fcvt_sd(0, 0);
        if (one) e.fmov_one(1);
        else { e.ldr(0, 17, 4); e.rev(0, 0); e.fmov_sw(1, 0); e.fcvt_sd(1, 1); }
        e.strd(0, 19, F0(fr));
        e.strd(1, 19, F1(fr));
    } else {
        e.ldrd(0, 19, F0(fr)); e.fcvt_ds(0, 0); e.fmov_ws(0, 0); e.rev(0, 0); e.str(0, 17, 0);
        if (!one) { e.ldrd(0, 19, F1(fr)); e.fcvt_ds(0, 0); e.fmov_ws(0, 0); e.rev(0, 0); e.str(0, 17, 4); }
    }
    sl.back = e.p;
    slows.push_back(sl);
    if (update) Update(ra, false, 0, d);
    return true;
}

bool Compiler::FpLoad(uint32_t fd, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, bool dbl, bool update) {
    if (update && ra == 0) return false;
    if (indexed) EaX(ra, rb); else EaD(ra, simm);
    EmitRead(dbl ? 8 : 4);
    if (dbl) {
        e.strx(0, 19, GOFF(fpr) + fd * 8u);
    } else {
        e.fmov_sw(0, 0);
        e.fcvt_sd(0, 0);
        e.strd(0, 19, GOFF(fpr) + fd * 8u);
        e.strd(0, 19, GOFF(ps1) + fd * 8u);
    }
    if (update) Update(ra, indexed, rb, simm);
    return true;
}

bool Compiler::FpStore(uint32_t fs, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, int kind, bool update) {
    if (update && ra == 0) return false;
    if (kind == 0) {
        e.ldrd(0, 19, GOFF(fpr) + fs * 8u);
        e.fcvt_ds(0, 0);
        e.fmov_ws(2, 0);
    } else if (kind == 1) {
        e.ldrx(2, 19, GOFF(fpr) + fs * 8u);
    } else {
        e.ldr(2, 19, GOFF(fpr) + fs * 8u);
    }
    if (indexed) EaX(ra, rb); else EaD(ra, simm);
    EmitWrite(kind == 1 ? 8 : 4, 2);
    if (update) Update(ra, indexed, rb, simm);
    return true;
}

bool Compiler::FpArith(uint32_t xo5) {
    switch (xo5) {
    case 18: e.fdiv(0, 0, 1); return true;
    case 20: e.fsub(0, 0, 1); return true;
    case 21: e.fadd(0, 0, 1); return true;
    case 25: e.fmul(0, 0, 2); return true;
    case 28: e.fnmsub(0, 0, 2, 1); return true; // a*c - b
    case 29: e.fmadd(0, 0, 2, 1); return true;  // a*c + b
    case 30: e.fnmsub(0, 0, 2, 1); e.fneg(0, 0); return true; // -(a*c - b), sign of zero as on PowerPC
    case 31: e.fmadd(0, 0, 2, 1); e.fneg(0, 0); return true;  // -(a*c + b)
    default: return false;
    }
}

bool Compiler::Op59(uint32_t insn) {
    uint32_t xo = (insn >> 1) & 31u, fd = (insn >> 21) & 31u, fa = (insn >> 16) & 31u, fb = (insn >> 11) & 31u, fc = (insn >> 6) & 31u;
    if (xo == 24) { // fres
        e.ldrd(1, 19, F0(fb));
        e.fmov_one(0);
        e.fdiv(0, 0, 1);
    } else {
        if (!(xo == 18 || xo == 20 || xo == 21 || xo == 25 || (xo >= 28 && xo <= 31))) return false;
        e.ldrd(0, 19, F0(fa));
        if (UsesB(xo)) e.ldrd(1, 19, F0(fb));
        if (UsesC(xo)) e.ldrd(2, 19, F0(fc));
        FpArith(xo);
    }
    RoundSingle(0);
    e.strd(0, 19, F0(fd));
    e.strd(0, 19, F1(fd));
    return true;
}

bool Compiler::Op63(uint32_t insn) {
    uint32_t xo5 = (insn >> 1) & 31u, xo10 = (insn >> 1) & 1023u;
    uint32_t fd = (insn >> 21) & 31u, fa = (insn >> 16) & 31u, fb = (insn >> 11) & 31u, fc = (insn >> 6) & 31u;
    if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 25 || (xo5 >= 28 && xo5 <= 31)) {
        e.ldrd(0, 19, F0(fa));
        if (UsesB(xo5)) e.ldrd(1, 19, F0(fb));
        if (UsesC(xo5)) e.ldrd(2, 19, F0(fc));
        FpArith(xo5);
        e.strd(0, 19, F0(fd));
        return true;
    }
    if (xo5 == 23) { // fsel
        e.ldrd(0, 19, F0(fa));
        e.ldrd(1, 19, F0(fb));
        e.ldrd(2, 19, F0(fc));
        e.fcmpz(0);
        e.fcsel(0, 2, 1, GE);
        e.strd(0, 19, F0(fd));
        return true;
    }
    if (xo5 == 26) { // frsqrte
        e.ldrd(1, 19, F0(fb));
        e.fsqrt(1, 1);
        e.fmov_one(0);
        e.fdiv(0, 0, 1);
        e.strd(0, 19, F0(fd));
        return true;
    }
    switch (xo10) {
    case 0: case 32: { // fcmpu / fcmpo
        uint32_t bf = (insn >> 23) & 7u;
        int cr = R(G_CR);
        e.ldrd(0, 19, F0(fa));
        e.ldrd(1, 19, F0(fb));
        e.fcmp(0, 1);
        e.cset(16, MI);
        e.cset(17, GT);
        e.orr(16, 17, 16, 1);
        e.cset(17, EQ);
        e.orr(16, 17, 16, 1);
        e.cset(17, VS);
        e.orr(16, 17, 16, 1);
        e.bfi(cr, 16, (7u - bf) * 4u, 4);
        Dirty(G_CR);
        return true;
    }
    case 12: // frsp
        e.ldrd(0, 19, F0(fb));
        RoundSingle(0);
        e.strd(0, 19, F0(fd));
        return true;
    case 14: case 15:
        // FCVTZS ignores FPSCR rounding and converts NaN to zero. Use the
        // shared interpreter conversion until those cases are emitted inline.
        return false;
    case 40:  e.ldrd(0, 19, F0(fb)); e.fneg(0, 0); e.strd(0, 19, F0(fd)); return true;
    case 72:  e.ldrx(16, 19, F0(fb)); e.strx(16, 19, F0(fd)); return true;
    case 136: e.ldrd(0, 19, F0(fb)); e.fabs_(0, 0); e.fneg(0, 0); e.strd(0, 19, F0(fd)); return true;
    case 264: e.ldrd(0, 19, F0(fb)); e.fabs_(0, 0); e.strd(0, 19, F0(fd)); return true;
    case 583: // mffs
        e.ldr(16, 19, GOFF(fpscr));
        e.strx(16, 19, F0(fd));
        return true;
    case 711: { // mtfsf
        uint32_t fm = (insn >> 17) & 0xFFu, mask = 0;
        for (int i = 0; i < 8; i++) if (fm & (1u << i)) mask |= 0xFu << (i * 4);
        if (mask == 0u) return true;
        e.ldr(17, 19, F0(fb));
        if (mask == 0xFFFFFFFFu) { e.str(17, 19, GOFF(fpscr)); return true; }
        e.movi(0, mask);
        e.ldr(16, 19, GOFF(fpscr));
        e.and_(17, 17, 0);
        e.bic(16, 16, 0);
        e.orr(16, 16, 17);
        e.str(16, 19, GOFF(fpscr));
        return true;
    }
    case 38: // mtfsb1
        e.ldr(17, 19, GOFF(fpscr));
        e.orrImm(17, 17, 1u << (31u - fd));
        e.str(17, 19, GOFF(fpscr));
        return true;
    case 70: // mtfsb0
        e.ldr(17, 19, GOFF(fpscr));
        e.andImm(17, 17, ~(1u << (31u - fd)));
        e.str(17, 19, GOFF(fpscr));
        return true;
    case 134: { // mtfsfi
        uint32_t bf = (insn >> 23) & 7u, imm = (insn >> 12) & 0xFu, sh = (7u - bf) * 4u;
        e.ldr(17, 19, GOFF(fpscr));
        e.andImm(17, 17, ~(0xFu << sh));
        if (imm) e.orrImm(17, 17, imm << sh);
        e.str(17, 19, GOFF(fpscr));
        return true;
    }
    default: return false;
    }
}

bool Compiler::Op4(uint32_t insn) {
    uint32_t xo6 = (insn >> 1) & 63u, xo5 = (insn >> 1) & 31u, xo10 = (insn >> 1) & 1023u;
    uint32_t fd = (insn >> 21) & 31u, fa = (insn >> 16) & 31u, fb = (insn >> 11) & 31u, fc = (insn >> 6) & 31u;
    if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) return false;
    if (xo10 == 1014) return false; // dcbz_l is handled before the FP check
    auto store = [&](bool round) {
        if (round) { RoundSingle(0); RoundSingle(3); }
        e.strd(0, 19, F0(fd));
        e.strd(3, 19, F1(fd));
    };
    // lane 0: a=d0 b=d1 c=d2 ; lane 1: a=d3 b=d4 c=d5
    auto loadA = [&] { e.ldrd(0, 19, F0(fa)); e.ldrd(3, 19, F1(fa)); };
    auto loadB = [&] { e.ldrd(1, 19, F0(fb)); e.ldrd(4, 19, F1(fb)); };
    auto loadC = [&] { e.ldrd(2, 19, F0(fc)); e.ldrd(5, 19, F1(fc)); };
    switch (xo5) {
    case 18: loadA(); loadB(); e.fdiv(0, 0, 1); e.fdiv(3, 3, 4); store(true); return true;
    case 20: loadA(); loadB(); e.fsub(0, 0, 1); e.fsub(3, 3, 4); store(true); return true;
    case 21: loadA(); loadB(); e.fadd(0, 0, 1); e.fadd(3, 3, 4); store(true); return true;
    case 25: loadA(); loadC(); e.fmul(0, 0, 2); e.fmul(3, 3, 5); store(true); return true;
    case 28: loadA(); loadB(); loadC(); e.fnmsub(0, 0, 2, 1); e.fnmsub(3, 3, 5, 4); store(true); return true;
    case 29: loadA(); loadB(); loadC(); e.fmadd(0, 0, 2, 1);  e.fmadd(3, 3, 5, 4);  store(true); return true;
    case 30: loadA(); loadB(); loadC(); e.fnmsub(0, 0, 2, 1); e.fnmsub(3, 3, 5, 4); e.fneg(0, 0); e.fneg(3, 3); store(true); return true;
    case 31: loadA(); loadB(); loadC(); e.fmadd(0, 0, 2, 1);  e.fmadd(3, 3, 5, 4);  e.fneg(0, 0); e.fneg(3, 3); store(true); return true;
    case 10: // ps_sum0: (a0 + b1, c1)
        e.ldrd(0, 19, F0(fa)); e.ldrd(1, 19, F1(fb)); e.ldrd(3, 19, F1(fc));
        e.fadd(0, 0, 1); store(true); return true;
    case 11: // ps_sum1: (c0, a0 + b1)
        e.ldrd(3, 19, F0(fa)); e.ldrd(1, 19, F1(fb)); e.ldrd(0, 19, F0(fc));
        e.fadd(3, 3, 1); store(true); return true;
    case 12: case 13: // ps_muls0 / ps_muls1
        loadA(); e.ldrd(2, 19, xo5 == 12 ? F0(fc) : F1(fc));
        e.fmul(0, 0, 2); e.fmul(3, 3, 2); store(true); return true;
    case 14: case 15: // ps_madds0 / ps_madds1
        loadA(); loadB(); e.ldrd(2, 19, xo5 == 14 ? F0(fc) : F1(fc));
        e.fmadd(0, 0, 2, 1); e.fmadd(3, 3, 2, 4); store(true); return true;
    default: break;
    }
    switch (xo10) {
    case 40:  loadB(); e.fneg(0, 1); e.fneg(3, 4); store(false); return true;
    case 72:  loadB(); e.fmov(0, 1); e.fmov(3, 4); store(false); return true;
    case 136: loadB(); e.fabs_(0, 1); e.fneg(0, 0); e.fabs_(3, 4); e.fneg(3, 3); store(false); return true;
    case 264: loadB(); e.fabs_(0, 1); e.fabs_(3, 4); store(false); return true;
    case 528: e.ldrd(0, 19, F0(fa)); e.ldrd(3, 19, F0(fb)); store(false); return true;
    case 560: e.ldrd(0, 19, F0(fa)); e.ldrd(3, 19, F1(fb)); store(false); return true;
    case 592: e.ldrd(0, 19, F1(fa)); e.ldrd(3, 19, F0(fb)); store(false); return true;
    case 624: e.ldrd(0, 19, F1(fa)); e.ldrd(3, 19, F1(fb)); store(false); return true;
    default: return false;
    }
}

} // namespace detail
} // namespace jit
} // namespace espresso
