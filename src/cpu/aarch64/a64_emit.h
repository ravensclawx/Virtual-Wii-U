#pragma once
// Minimal AArch64 instruction encoder used by the Espresso (PowerPC) JIT.
// Register numbers are plain ints 0..30; 31 is wzr/xzr or sp depending on the instruction.
#include <cstdint>
#include <cstddef>

namespace a64 {

enum Cond : uint32_t { EQ = 0, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
inline Cond Invert(Cond c) { return Cond(uint32_t(c) ^ 1u); }
constexpr int ZR = 31;
constexpr int SP = 31;

// Encodes a 32-bit logical (bitmask) immediate. Returns false when `v` is not representable.
inline bool EncLogImm32(uint32_t v, uint32_t& immr, uint32_t& imms) {
    if (v == 0u || v == 0xFFFFFFFFu) return false;
    for (uint32_t e = 2; e <= 32; e <<= 1) {
        uint32_t mask = (e == 32) ? 0xFFFFFFFFu : ((1u << e) - 1u);
        uint32_t p = v & mask;
        bool rep = true;
        for (uint32_t s = e; s < 32; s += e) {
            if (((v >> s) & mask) != p) { rep = false; break; }
        }
        if (!rep || p == 0u || p == mask) continue;
        uint32_t ones = uint32_t(__builtin_popcount(p));
        uint32_t run = (1u << ones) - 1u;
        for (uint32_t r = 0; r < e; r++) {
            uint32_t rot = r ? (((p << r) | (p >> (e - r))) & mask) : p;
            if (rot == run) {
                immr = r;
                imms = ((~(e * 2u - 1u)) & 0x3Fu) | (ones - 1u);
                return true;
            }
        }
    }
    return false;
}

struct Emitter {
    uint32_t* p = nullptr;

    void w(uint32_t v) { *p++ = v; }

    // ---- moves / immediates ----
    void mov(int rd, int rm)  { w(0x2A0003E0u | uint32_t(rm) << 16 | uint32_t(rd)); }
    void movx(int rd, int rm) { w(0xAA0003E0u | uint32_t(rm) << 16 | uint32_t(rd)); }
    void movz(int rd, uint32_t imm16, uint32_t hw = 0) { w(0x52800000u | hw << 21 | imm16 << 5 | uint32_t(rd)); }
    void movk(int rd, uint32_t imm16, uint32_t hw)     { w(0x72800000u | hw << 21 | imm16 << 5 | uint32_t(rd)); }
    void movn(int rd, uint32_t imm16, uint32_t hw = 0) { w(0x12800000u | hw << 21 | imm16 << 5 | uint32_t(rd)); }
    void movi(int rd, uint32_t v) {
        uint32_t r, s;
        if ((v & 0xFFFF0000u) == 0u) movz(rd, v);
        else if ((v & 0x0000FFFFu) == 0u) movz(rd, v >> 16, 1);
        else if ((~v & 0xFFFF0000u) == 0u) movn(rd, ~v & 0xFFFFu);
        else if ((~v & 0x0000FFFFu) == 0u) movn(rd, (~v >> 16) & 0xFFFFu, 1);
        else if (EncLogImm32(v, r, s)) w(0x32000000u | r << 16 | s << 10 | 31u << 5 | uint32_t(rd));
        else { movz(rd, v & 0xFFFFu); movk(rd, v >> 16, 1); }
    }
    void movi64(int rd, uint64_t v) {
        w(0xD2800000u | uint32_t(v & 0xFFFFu) << 5 | uint32_t(rd));
        for (uint32_t hw = 1; hw < 4; hw++) {
            uint32_t part = uint32_t((v >> (16u * hw)) & 0xFFFFu);
            if (part) w(0xF2800000u | hw << 21 | part << 5 | uint32_t(rd));
        }
    }

    // ---- add / sub ----
    void addi(int rd, int rn, uint32_t imm12, uint32_t sh = 0)  { w(0x11000000u | sh << 22 | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void subi(int rd, int rn, uint32_t imm12, uint32_t sh = 0)  { w(0x51000000u | sh << 22 | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void addsi(int rd, int rn, uint32_t imm12, uint32_t sh = 0) { w(0x31000000u | sh << 22 | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void subsi(int rd, int rn, uint32_t imm12, uint32_t sh = 0) { w(0x71000000u | sh << 22 | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void addix(int rd, int rn, uint32_t imm12, uint32_t sh = 0) { w(0x91000000u | sh << 22 | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void subix(int rd, int rn, uint32_t imm12, uint32_t sh = 0) { w(0xD1000000u | sh << 22 | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void add(int rd, int rn, int rm, uint32_t lsl = 0)  { w(0x0B000000u | uint32_t(rm) << 16 | lsl << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void sub(int rd, int rn, int rm, uint32_t lsl = 0)  { w(0x4B000000u | uint32_t(rm) << 16 | lsl << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void adds(int rd, int rn, int rm) { w(0x2B000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void subs(int rd, int rn, int rm) { w(0x6B000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void addx(int rd, int rn, int rm, uint32_t lsl = 0) { w(0x8B000000u | uint32_t(rm) << 16 | lsl << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void addx_uxtw(int rd, int rn, int rm) { w(0x8B204000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); } // xd = xn + zext(wm)
    void adcs(int rd, int rn, int rm) { w(0x3A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void sbcs(int rd, int rn, int rm) { w(0x7A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void neg(int rd, int rm) { sub(rd, ZR, rm); }
    void cmp(int rn, int rm)  { subs(ZR, rn, rm); }
    void cmpx(int rn, int rm) { w(0xEB00001Fu | uint32_t(rm) << 16 | uint32_t(rn) << 5); }
    void cmpi(int rn, uint32_t imm12) { subsi(ZR, rn, imm12); }
    void cmni(int rn, uint32_t imm12) { addsi(ZR, rn, imm12); }
    void ccmni(int rn, uint32_t imm5, uint32_t nzcv, Cond c) { w(0x3A400800u | imm5 << 16 | uint32_t(c) << 12 | uint32_t(rn) << 5 | nzcv); }
    void ccmp(int rn, int rm, uint32_t nzcv, Cond c) { w(0x7A400000u | uint32_t(rm) << 16 | uint32_t(c) << 12 | uint32_t(rn) << 5 | nzcv); }

    // rd = rn + imm (no flags). May use w16 as scratch.
    void addImm(int rd, int rn, int32_t imm) {
        if (imm == 0) { if (rd != rn) mov(rd, rn); return; }
        bool negv = imm < 0;
        uint32_t u = negv ? (0u - uint32_t(imm)) : uint32_t(imm);
        if (u < 4096u) { negv ? subi(rd, rn, u) : addi(rd, rn, u); }
        else if ((u & 0xFFFu) == 0u && (u >> 12) < 4096u) { negv ? subi(rd, rn, u >> 12, 1) : addi(rd, rn, u >> 12, 1); }
        else if (u < (1u << 24)) {
            if (negv) { subi(rd, rn, u & 0xFFFu); subi(rd, rd, u >> 12, 1); }
            else      { addi(rd, rn, u & 0xFFFu); addi(rd, rd, u >> 12, 1); }
        } else { movi(16, uint32_t(imm)); add(rd, rn, 16); }
    }

    // ---- logical ----
    void and_(int rd, int rn, int rm, uint32_t lsl = 0) { w(0x0A000000u | uint32_t(rm) << 16 | lsl << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void bic(int rd, int rn, int rm)  { w(0x0A200000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void orr(int rd, int rn, int rm, uint32_t lsl = 0)  { w(0x2A000000u | uint32_t(rm) << 16 | lsl << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void orrx_lsl(int rd, int rn, int rm, uint32_t sh) { w(0xAA000000u | uint32_t(rm) << 16 | sh << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void orrx(int rd, int rn, int rm) { w(0xAA000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void orn(int rd, int rn, int rm)  { w(0x2A200000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void eorx(int rd, int rn, int rm) { w(0xCA000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void cmpix(int rn, uint32_t imm12) { w(0xF100001Fu | imm12 << 10 | uint32_t(rn) << 5); }
    void eor(int rd, int rn, int rm)  { w(0x4A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void eon(int rd, int rn, int rm)  { w(0x4A200000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void mvn(int rd, int rm) { orn(rd, ZR, rm); }
    // and with a shifted-right operand: rd = rn & (rm >> lsr)
    void and_lsr(int rd, int rn, int rm, uint32_t lsr) { w(0x0A400000u | uint32_t(rm) << 16 | lsr << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    // Immediate forms: fall back to w16 when the constant is not a bitmask immediate.
    void andImm(int rd, int rn, uint32_t v) {
        uint32_t r, s;
        if (v == 0u) movz(rd, 0);
        else if (v == 0xFFFFFFFFu) { if (rd != rn) mov(rd, rn); }
        else if (EncLogImm32(v, r, s)) w(0x12000000u | r << 16 | s << 10 | uint32_t(rn) << 5 | uint32_t(rd));
        else { movi(16, v); and_(rd, rn, 16); }
    }
    void orrImm(int rd, int rn, uint32_t v) {
        uint32_t r, s;
        if (v == 0u) { if (rd != rn) mov(rd, rn); }
        else if (EncLogImm32(v, r, s)) w(0x32000000u | r << 16 | s << 10 | uint32_t(rn) << 5 | uint32_t(rd));
        else { movi(16, v); orr(rd, rn, 16); }
    }
    void eorImm(int rd, int rn, uint32_t v) {
        uint32_t r, s;
        if (v == 0u) { if (rd != rn) mov(rd, rn); }
        else if (EncLogImm32(v, r, s)) w(0x52000000u | r << 16 | s << 10 | uint32_t(rn) << 5 | uint32_t(rd));
        else { movi(16, v); eor(rd, rn, 16); }
    }
    // tst rn, #v : v must be a bitmask immediate
    bool tstImm(int rn, uint32_t v) {
        uint32_t r, s;
        if (!EncLogImm32(v, r, s)) return false;
        w(0x7200001Fu | r << 16 | s << 10 | uint32_t(rn) << 5);
        return true;
    }

    // ---- shifts / bitfields ----
    void ubfm(int rd, int rn, uint32_t immr, uint32_t imms) { w(0x53000000u | immr << 16 | imms << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void sbfm(int rd, int rn, uint32_t immr, uint32_t imms) { w(0x13000000u | immr << 16 | imms << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void bfm(int rd, int rn, uint32_t immr, uint32_t imms)  { w(0x33000000u | immr << 16 | imms << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lsl(int rd, int rn, uint32_t s) { ubfm(rd, rn, (32u - s) & 31u, 31u - s); }
    void lsr(int rd, int rn, uint32_t s) { ubfm(rd, rn, s, 31u); }
    void asr(int rd, int rn, uint32_t s) { sbfm(rd, rn, s, 31u); }
    void ror(int rd, int rn, uint32_t s) { w(0x13800000u | uint32_t(rn) << 16 | s << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void ubfx(int rd, int rn, uint32_t lsb, uint32_t width) { ubfm(rd, rn, lsb, lsb + width - 1u); }
    void bfi(int rd, int rn, uint32_t lsb, uint32_t width)  { bfm(rd, rn, (32u - lsb) & 31u, width - 1u); }
    void sxtb(int rd, int rn) { sbfm(rd, rn, 0, 7); }
    void sxth(int rd, int rn) { sbfm(rd, rn, 0, 15); }
    void sxtw(int rd, int rn) { w(0x93407C00u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lsrx(int rd, int rn, uint32_t s) { w(0xD340FC00u | s << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lslvx(int rd, int rn, int rm) { w(0x9AC02000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lsrvx(int rd, int rn, int rm) { w(0x9AC02400u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void asrvx(int rd, int rn, int rm) { w(0x9AC02800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void rorv(int rd, int rn, int rm)  { w(0x1AC02C00u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }

    // ---- multiply / divide / misc ----
    void mul(int rd, int rn, int rm)   { w(0x1B007C00u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void smull(int rd, int rn, int rm) { w(0x9B207C00u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void umull(int rd, int rn, int rm) { w(0x9BA07C00u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void sdiv(int rd, int rn, int rm)  { w(0x1AC00C00u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void udiv(int rd, int rn, int rm)  { w(0x1AC00800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void clz(int rd, int rn)   { w(0x5AC01000u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void rev(int rd, int rn)   { w(0x5AC00800u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void rev16(int rd, int rn) { w(0x5AC00400u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void revx(int rd, int rn)  { w(0xDAC00C00u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void csel(int rd, int rn, int rm, Cond c) { w(0x1A800000u | uint32_t(rm) << 16 | uint32_t(c) << 12 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void cselx(int rd, int rn, int rm, Cond c) { w(0x9A800000u | uint32_t(rm) << 16 | uint32_t(c) << 12 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void ldumaxal(int rs, int rt, int rn) { w(0xF8E06000u | uint32_t(rs) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void cinc(int rd, int rn, Cond c) { w(0x1A800400u | uint32_t(rn) << 16 | uint32_t(Invert(c)) << 12 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lslv(int rd, int rn, int rm) { w(0x1AC02000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void orr_lsr(int rd, int rn, int rm, uint32_t s) { w(0x2A400000u | uint32_t(rm) << 16 | s << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void cmp_lsr(int rn, int rm, uint32_t s) { w(0x6B40001Fu | uint32_t(rm) << 16 | s << 10 | uint32_t(rn) << 5); }
    void cset(int rd, Cond c) { w(0x1A9F07E0u | uint32_t(Invert(c)) << 12 | uint32_t(rd)); }

    // ---- branches (offsets are in instructions, patched later when 0) ----
    void b(ptrdiff_t off = 0)  { w(0x14000000u | (uint32_t(off) & 0x03FFFFFFu)); }
    void bl(ptrdiff_t off = 0) { w(0x94000000u | (uint32_t(off) & 0x03FFFFFFu)); }
    void bto(const uint32_t* target)  { b(target - p); }
    void blto(const uint32_t* target) { bl(target - p); }
    void bcond(Cond c, ptrdiff_t off = 0) { w(0x54000000u | (uint32_t(off) & 0x7FFFFu) << 5 | uint32_t(c)); }
    void cbz(int rt, ptrdiff_t off = 0)   { w(0x34000000u | (uint32_t(off) & 0x7FFFFu) << 5 | uint32_t(rt)); }
    void cbzx(int rt, ptrdiff_t off = 0)  { w(0xB4000000u | (uint32_t(off) & 0x7FFFFu) << 5 | uint32_t(rt)); }
    void cbnz(int rt, ptrdiff_t off = 0)  { w(0x35000000u | (uint32_t(off) & 0x7FFFFu) << 5 | uint32_t(rt)); }
    void cbnzx(int rt, ptrdiff_t off = 0) { w(0xB5000000u | (uint32_t(off) & 0x7FFFFu) << 5 | uint32_t(rt)); }
    void tbz(int rt, uint32_t bit, ptrdiff_t off = 0)  { w(0x36000000u | bit << 19 | (uint32_t(off) & 0x3FFFu) << 5 | uint32_t(rt)); }
    void tbnz(int rt, uint32_t bit, ptrdiff_t off = 0) { w(0x37000000u | bit << 19 | (uint32_t(off) & 0x3FFFu) << 5 | uint32_t(rt)); }
    void br(int rn)  { w(0xD61F0000u | uint32_t(rn) << 5); }
    void blr(int rn) { w(0xD63F0000u | uint32_t(rn) << 5); }
    void ret() { w(0xD65F03C0u); }

    // ---- memory: base + unsigned scaled offset ----
    void ldr(int rt, int rn, uint32_t off)  { w(0xB9400000u | (off >> 2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void str(int rt, int rn, uint32_t off)  { w(0xB9000000u | (off >> 2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldrx(int rt, int rn, uint32_t off) { w(0xF9400000u | (off >> 3) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void strx(int rt, int rn, uint32_t off) { w(0xF9000000u | (off >> 3) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldrd(int vt, int rn, uint32_t off) { w(0xFD400000u | (off >> 3) << 10 | uint32_t(rn) << 5 | uint32_t(vt)); }
    void strd(int vt, int rn, uint32_t off) { w(0xFD000000u | (off >> 3) << 10 | uint32_t(rn) << 5 | uint32_t(vt)); }
    // ---- memory: [xn, wm, uxtw] ----
    void ldrb(int rt, int rn, uint32_t off) { w(0x39400000u | off << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void strb(int rt, int rn, uint32_t off) { w(0x39000000u | off << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldrb_x(int rt, int rn, int rm)  { w(0x38604800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldrh_x(int rt, int rn, int rm)  { w(0x78604800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldr_lsl2(int rt, int rn, int rm) { w(0xB8607800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); } // wt = [xn + xm * 4]
    void ldr_x(int rt, int rn, int rm)   { w(0xB8604800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldrx_x(int rt, int rn, int rm)  { w(0xF8604800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void strb_x(int rt, int rn, int rm)  { w(0x38204800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void strh_x(int rt, int rn, int rm)  { w(0x78204800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void str_x(int rt, int rn, int rm)   { w(0xB8204800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void strx_x(int rt, int rn, int rm)  { w(0xF8204800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    // ---- pairs (64-bit) ----
    void stp_pre(int rt, int rt2, int rn, int32_t off)  { w(0xA9800000u | (uint32_t(off / 8) & 0x7Fu) << 15 | uint32_t(rt2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldp_post(int rt, int rt2, int rn, int32_t off) { w(0xA8C00000u | (uint32_t(off / 8) & 0x7Fu) << 15 | uint32_t(rt2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void stp(int rt, int rt2, int rn, int32_t off) { w(0xA9000000u | (uint32_t(off / 8) & 0x7Fu) << 15 | uint32_t(rt2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldp(int rt, int rt2, int rn, int32_t off) { w(0xA9400000u | (uint32_t(off / 8) & 0x7Fu) << 15 | uint32_t(rt2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldpw(int rt, int rt2, int rn, int32_t off) { w(0x29400000u | (uint32_t(off / 4) & 0x7Fu) << 15 | uint32_t(rt2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }

    // ---- floating point (double unless noted) ----
    void fadd(int rd, int rn, int rm) { w(0x1E602800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fsub(int rd, int rn, int rm) { w(0x1E603800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fmul(int rd, int rn, int rm) { w(0x1E600800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fdiv(int rd, int rn, int rm) { w(0x1E601800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    // rd = ra + rn*rm
    void fmadd(int rd, int rn, int rm, int ra)  { w(0x1F400000u | uint32_t(rm) << 16 | uint32_t(ra) << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    // rd = ra - rn*rm
    void fmsub(int rd, int rn, int rm, int ra)  { w(0x1F408000u | uint32_t(rm) << 16 | uint32_t(ra) << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    // rd = -ra - rn*rm
    void fnmadd(int rd, int rn, int rm, int ra) { w(0x1F600000u | uint32_t(rm) << 16 | uint32_t(ra) << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    // rd = rn*rm - ra
    void fnmsub(int rd, int rn, int rm, int ra) { w(0x1F608000u | uint32_t(rm) << 16 | uint32_t(ra) << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fmov(int rd, int rn)  { w(0x1E604000u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fabs_(int rd, int rn) { w(0x1E60C000u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fneg(int rd, int rn)  { w(0x1E614000u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fsqrt(int rd, int rn) { w(0x1E61C000u | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fcvt_ds(int sd, int dn) { w(0x1E624000u | uint32_t(dn) << 5 | uint32_t(sd)); } // double -> single
    void fcvt_sd(int dd, int sn) { w(0x1E22C000u | uint32_t(sn) << 5 | uint32_t(dd)); } // single -> double
    void fcmp(int rn, int rm) { w(0x1E602000u | uint32_t(rm) << 16 | uint32_t(rn) << 5); }
    void fcmpz(int rn) { w(0x1E602008u | uint32_t(rn) << 5); }
    void fcsel(int rd, int rn, int rm, Cond c) { w(0x1E600C00u | uint32_t(rm) << 16 | uint32_t(c) << 12 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void fcvtzs(int wd, int dn) { w(0x1E780000u | uint32_t(dn) << 5 | uint32_t(wd)); }
    void fmov_xd(int xd, int dn) { w(0x9E660000u | uint32_t(dn) << 5 | uint32_t(xd)); } // x <- d
    void fmov_dx(int dd, int xn) { w(0x9E670000u | uint32_t(xn) << 5 | uint32_t(dd)); } // d <- x
    void fmov_ws(int wd, int sn) { w(0x1E260000u | uint32_t(sn) << 5 | uint32_t(wd)); } // w <- s
    void fmov_sw(int sd, int wn) { w(0x1E270000u | uint32_t(wn) << 5 | uint32_t(sd)); } // s <- w
    void fmov_one(int dd) { w(0x1E6E1000u | uint32_t(dd)); } // d = 1.0
};

inline void PatchB(uint32_t* site, const uint32_t* target) {
    *site = (*site & 0xFC000000u) | (uint32_t(target - site) & 0x03FFFFFFu);
}
inline void Patch19(uint32_t* site, const uint32_t* target) {
    *site = (*site & 0xFF00001Fu) | ((uint32_t(target - site) & 0x7FFFFu) << 5);
}
inline void Patch14(uint32_t* site, const uint32_t* target) {
    *site = (*site & 0xFFF8001Fu) | ((uint32_t(target - site) & 0x3FFFu) << 5);
}

} // namespace a64
