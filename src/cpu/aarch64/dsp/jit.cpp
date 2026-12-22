// arm64 recompiler for the audio DSP.
//
// Straight-line runs of DSP instructions are compiled to host code. Everything that carries the mixing
// load (accumulator arithmetic, multiplies, the "extended" load/store halves of an opcode, register and
// memory moves, and the loop back-edge) is emitted natively; control flow and rarely used forms are run
// by calling the interpreter for that one instruction, which keeps the two exactly in step.
//
// Registers stay in memory (they are 16-bit halves of 40-bit values, and the hot loops are short), so a
// block needs no state write-back and can be left at any instruction.
//
//   x19 DspCore*     x20 &r_[0]     x21 data memory     x22 instructions left in this time slice
//   x23/x24 values an extended opcode loaded, written to their registers after the main operation
//
// jit.dsp.off=1 uses the interpreter. jit.dsp.verify=1 runs every block in both and compares.
#include "debug/switches.h"
#include "cpu/dsp/dsp.h"
#include "cpu/aarch64/a64_emit.h"

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace console {

namespace {
enum : uint32_t {
    AR0 = 0, IX0 = 4, WR0 = 8, ST0 = 12, ACH0 = 16, CR = 18, SR = 19,
    PRODL = 20, PRODM = 21, PRODH = 22, PRODM2 = 23,
    AXL0 = 24, AXL1 = 25, AXH0 = 26, AXH1 = 27, ACL0 = 28, ACL1 = 29, ACM0 = 30, ACM1 = 31,
};
constexpr size_t kCodeSize = 8u << 20;
constexpr uint32_t kMaxBlock = 48;

uint32_t InsnSize(uint16_t op) {
    if ((op & 0xFFE0u) == 0x0080u || (op & 0xFFE0u) == 0x00C0u || (op & 0xFFE0u) == 0x00E0u) return 2;
    if ((op & 0xFFE0u) == 0x0060u) return 2;
    if ((op & 0xFF00u) == 0x1100u || (op & 0xFF00u) == 0x1600u) return 2;
    if ((op & 0xFE00u) == 0x0200u) {
        uint32_t sub = op & 0x00F0u;
        if (sub == 0x10u || sub == 0x70u || sub == 0xD0u || sub == 0xF0u) return 1;
        if ((op & 0xFEFFu) == 0x02CAu || (op & 0xFEFFu) == 0x02CBu) return 1;
        return 2;
    }
    return 1;
}
bool IsStackReg(uint32_t reg) { return reg >= ST0 && reg < ST0 + 4; }

enum Kind { kNative, kFallback, kControl };
// Flag effect of an instruction, for skipping flag computation nobody reads.
enum Fx { fxNone, fxWrite, fxRead };
struct Insn { uint16_t pc, op, imm; uint8_t size; Kind kind; Fx fx; bool flagsLive; };
} // namespace

struct DspJit {
    DspCore& c;
    uint32_t* base = nullptr;
    uint32_t* cur = nullptr;
    uint32_t* limit = nullptr;
    uint32_t* exitStub = nullptr;
    int64_t (*enter)(DspCore*, uint16_t*, uint16_t*, int64_t, uint32_t*) = nullptr;
    std::vector<uint32_t*> table = std::vector<uint32_t*>(65536, nullptr);
    std::vector<uint8_t> blockLen = std::vector<uint8_t>(65536, 0);
    std::vector<uint8_t> verifyLeft = std::vector<uint8_t>(65536, 0);
    std::vector<uint8_t> loopEnd = std::vector<uint8_t>(65536, 0);
    std::vector<uint32_t> fallbackHist = std::vector<uint32_t>(65536, 0);
    bool ok = false, verify = false, stats = false;
    uint32_t offPc = 0, offSp = 0, offStack = 0;
    uint64_t blocks = 0, mismatches = 0, ran = 0;
    a64::Emitter e;

    explicit DspJit(DspCore& core) : c(core) {}

    // ---- helpers the generated code calls ----
    static void H_Interp(DspCore* d, uint32_t pc) {
        d->pc_ = uint16_t(pc);
        if (d->jit_->stats) d->jit_->fallbackHist[d->Code(uint16_t(pc))]++;
        d->Step();
    }
    static uint32_t H_HwRead(DspCore* d, uint32_t addr) { return d->HwRead(uint16_t(addr)); }
    static void H_HwWrite(DspCore* d, uint32_t addr, uint32_t v) { d->HwWrite(uint16_t(addr), uint16_t(v)); }
    static uint32_t H_DecAr(DspCore* d, uint32_t reg) { return d->DecAr(int(reg)); }
    static uint32_t H_AddAr(DspCore* d, uint32_t reg, uint32_t ixReg) { return d->AddAr(int(reg), int16_t(d->r_[ixReg])); }
    static uint32_t H_SubAr(DspCore* d, uint32_t reg, uint32_t ixReg) { return d->SubAr(int(reg), int16_t(d->r_[ixReg])); }

    // ---- raw encodings the shared emitter does not have ----
    static uint32_t R(uint32_t reg) { return reg * 2u; }
    void ldrh(int rt, uint32_t off, int rn = 20) { e.w(0x79400000u | (off >> 1) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void strh(int rt, uint32_t off, int rn = 20) { e.w(0x79000000u | (off >> 1) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void ldrshx(int rt, uint32_t off) { e.w(0x79800000u | (off >> 1) << 10 | 20u << 5 | uint32_t(rt)); }
    void ldrsbx(int rt, uint32_t off) { e.w(0x39800000u | off << 10 | 20u << 5 | uint32_t(rt)); }
    void ldrhIdx(int rt, int rn, int rm) { e.w(0x78605800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); } // [xn, wm, uxtw #1]
    void strhIdx(int rt, int rn, int rm) { e.w(0x78205800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void orrxLsl(int rd, int rn, int rm, uint32_t sh) { e.w(0xAA000000u | uint32_t(rm) << 16 | sh << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void subx(int rd, int rn, int rm) { e.w(0xCB000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void andx(int rd, int rn, int rm) { e.w(0x8A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void eorx(int rd, int rn, int rm) { e.w(0xCA000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void mulx(int rd, int rn, int rm) { e.w(0x9B007C00u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void negx(int rd, int rm) { e.w(0xCB0003E0u | uint32_t(rm) << 16 | uint32_t(rd)); }
    void ubfmx(int rd, int rn, uint32_t immr, uint32_t imms) { e.w(0xD3400000u | immr << 16 | imms << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void sbfmx(int rd, int rn, uint32_t immr, uint32_t imms) { e.w(0x93400000u | immr << 16 | imms << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lslx(int rd, int rn, uint32_t s) { if (s == 0) { if (rd != rn) e.movx(rd, rn); } else ubfmx(rd, rn, (64u - s) & 63u, 63u - s); }
    void lsrx(int rd, int rn, uint32_t s) { if (s == 0) { if (rd != rn) e.movx(rd, rn); } else ubfmx(rd, rn, s, 63u); }
    void asrx(int rd, int rn, uint32_t s) { if (s == 0) { if (rd != rn) e.movx(rd, rn); } else sbfmx(rd, rn, s, 63u); }
    void sext40(int rd, int rn) { sbfmx(rd, rn, 0, 39); }
    void ubfxx(int rd, int rn, uint32_t lsb, uint32_t width) { ubfmx(rd, rn, lsb, lsb + width - 1u); }
    void cmpx0(int rn) { e.w(0xF100001Fu | uint32_t(rn) << 5); }
    void subsix(int rd, int rn, uint32_t imm12) { e.w(0xF1000000u | imm12 << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void cselx(int rd, int rn, int rm, a64::Cond cc) { e.w(0x9A800000u | uint32_t(rm) << 16 | uint32_t(cc) << 12 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void eorLsl1(int rd, int rn) { e.w(0x4A000000u | uint32_t(rn) << 16 | 1u << 10 | uint32_t(rn) << 5 | uint32_t(rd)); } // rd = rn ^ (rn << 1)
    uint32_t* tbzX(int rt, uint32_t bit) { uint32_t* s = e.p; e.w(0x36000000u | (bit >> 5) << 31 | (bit & 31u) << 19 | uint32_t(rt)); return s; }
    uint32_t* tbnzX(int rt, uint32_t bit) { uint32_t* s = e.p; e.w(0x37000000u | (bit >> 5) << 31 | (bit & 31u) << 19 | uint32_t(rt)); return s; }
    uint32_t* bcc(a64::Cond cc) { uint32_t* s = e.p; e.bcond(cc, 0); return s; }
    uint32_t* jmp() { uint32_t* s = e.p; e.b(0); return s; }
    uint32_t* cbz(int rt) { uint32_t* s = e.p; e.cbz(rt, 0); return s; }
    void here19(uint32_t* site) { a64::Patch19(site, e.p); }
    void here14(uint32_t* site) { a64::Patch14(site, e.p); }
    void hereB(uint32_t* site) { a64::PatchB(site, e.p); }
    void call(const void* fn) { e.movi64(16, uint64_t(reinterpret_cast<uintptr_t>(fn))); e.blr(16); }

    // ---- register groups ----
    void loadAcc(int d, uint32_t i) { // sign-extended 40-bit accumulator
        ldrh(d, R(ACL0 + i)); ldrh(16, R(ACM0 + i)); orrxLsl(d, d, 16, 16);
        ldrsbx(16, R(ACH0 + i)); orrxLsl(d, d, 16, 32);
    }
    void storeAcc(uint32_t i, int s) {
        strh(s, R(ACL0 + i)); lsrx(16, s, 16); strh(16, R(ACM0 + i));
        lsrx(16, s, 32); e.sxtb(16, 16); strh(16, R(ACH0 + i));
    }
    void loadAx(int d, uint32_t i) { ldrh(d, R(AXL0 + i)); ldrshx(16, R(AXH0 + i)); orrxLsl(d, d, 16, 16); }
    void loadProd(int d) {
        ldrh(d, R(PRODL)); ldrh(16, R(PRODM)); ldrh(17, R(PRODM2)); e.addx(16, 16, 17);
        e.addx(d, d, 16, 16); ldrsbx(16, R(PRODH)); e.addx(d, d, 16, 32); sext40(d, d);
    }
    void storeProd(int s) {
        strh(s, R(PRODL)); lsrx(16, s, 16); strh(16, R(PRODM));
        lsrx(16, s, 32); e.andImm(16, 16, 0xFFu); strh(16, R(PRODH)); strh(a64::ZR, R(PRODM2));
    }
    void roundTo16(int d) { // the DSP's rounding of the low word (round half to even at bit 16)
        ubfxx(16, d, 16, 1); e.addx(d, d, 16); e.movz(17, 0x7FFF); e.addx(d, d, 17);
        lsrx(d, d, 16); lslx(d, d, 16);
    }
    void prodRound(int d) { loadProd(d); roundTo16(d); }
    // d = product of two registers in the mode SR selects. sign: 0 signed, 1 both unsigned when SU, 2 first unsigned when SU.
    void emitMul(int d, uint32_t regA, uint32_t regB, int sign) {
        ldrshx(d, R(regA)); ldrshx(17, R(regB)); ldrh(16, R(SR));
        if (sign) {
            uint32_t* skip = tbzX(16, 15);
            ubfxx(d, d, 0, 16);
            if (sign == 1) ubfxx(17, 17, 0, 16);
            here14(skip);
        }
        mulx(d, d, 17);
        uint32_t* noDouble = tbnzX(16, 13);
        lslx(d, d, 1);
        here14(noDouble);
    }

    // ---- flags ----
    void flags64(int v, int carry = -1, int ovf = -1) { // v: sign-extended 40-bit result
        ldrh(9, R(SR)); e.andImm(9, 9, 0xFFC0u);
        if (carry >= 0) e.orr(9, 9, carry);
        if (ovf >= 0) { e.orr(9, 9, ovf, 1); e.orr(9, 9, ovf, 7); }
        cmpx0(v); e.cset(10, a64::EQ); e.orr(9, 9, 10, 2);
        lsrx(10, v, 63); e.orr(9, 9, 10, 3);
        e.sxtw(10, v); e.cmpx(10, v); e.cset(10, a64::NE); e.orr(9, 9, 10, 4);
        eorLsl1(10, v); e.mvn(10, 10); e.lsr(10, 10, 31); e.orr(9, 9, 10, 5);
        strh(9, R(SR));
    }
    void flags16(int v, int above = -1) { // v: zero-extended 16-bit result
        ldrh(9, R(SR)); e.andImm(9, 9, 0xFFC0u);
        e.cmpi(v, 0); e.cset(10, a64::EQ); e.orr(9, 9, 10, 2);
        e.ubfx(10, v, 15, 1); e.orr(9, 9, 10, 3);
        if (above >= 0) e.orr(9, 9, above, 4);
        eorLsl1(10, v); e.mvn(10, 10); e.ubfx(10, 10, 15, 1); e.orr(9, 9, 10, 5);
        strh(9, R(SR));
    }
    void stickyOverflow(int t) { // t bit 39 = overflow; only the sticky bit when the other flags are dead
        uint32_t* skip = tbzX(t, 39);
        ldrh(9, R(SR)); e.orrImm(9, 9, 0x80u); strh(9, R(SR));
        here14(skip);
    }
    // acc[d] += x1 (sub: -=), flags as the interpreter computes them. keep=false: compare only.
    void addSub(uint32_t d, bool sub, bool keep, bool live) {
        loadAcc(0, d);
        if (sub) subx(2, 0, 1); else e.addx(2, 0, 1);
        if (keep) storeAcc(d, 2);
        sext40(2, 2);
        if (sub) negx(5, 1);
        eorx(4, 0, 2); eorx(5, sub ? 5 : 1, 2); andx(4, 4, 5);
        if (live) {
            e.cmpx(0, 2); e.cset(3, sub ? a64::HS : a64::HI);
            ubfxx(4, 4, 39, 1);
            flags64(2, 3, 4);
        } else stickyOverflow(4);
    }
    void setAccFlags(uint32_t d, int v, bool live) { storeAcc(d, v); if (live) { sext40(v, v); flags64(v); } }

    // ---- data memory ----
    // w1 = address; result in w0
    void dread() {
        e.lsr(16, 1, 8); e.cmpi(16, 0xFF);
        uint32_t* fast = bcc(a64::NE);
        e.movx(0, 19); call(reinterpret_cast<const void*>(&H_HwRead));
        uint32_t* done = jmp();
        here19(fast);
        ldrhIdx(0, 21, 1);
        hereB(done);
    }
    // w1 = address, w2 = value
    void dwrite() {
        e.lsr(16, 1, 8); e.cmpi(16, 0xFF);
        uint32_t* fast = bcc(a64::NE);
        e.movx(0, 19); call(reinterpret_cast<const void*>(&H_HwWrite));
        uint32_t* done = jmp();
        here19(fast);
        strhIdx(2, 21, 1);
        hereB(done);
    }
    // w0 = register value as a store sees it (the middle word of an accumulator saturates in 40-bit mode)
    void readRegSat(uint32_t reg) {
        ldrh(0, R(reg));
        if (reg != ACM0 && reg != ACM1) return;
        ldrh(3, R(SR));
        uint32_t* plain = tbzX(3, 14);
        loadAcc(1, reg - ACM0);
        e.sxtw(2, 1); e.cmpx(2, 1);
        uint32_t* fits = bcc(a64::EQ);
        e.movz(0, 0x7FFF); e.movz(3, 0x8000);
        cmpx0(1); e.csel(0, 0, 3, a64::GT);
        here19(fits);
        here14(plain);
    }
    void extendAcc(uint32_t reg, int v) { // after loading the middle word in 40-bit mode
        if (reg != ACM0 && reg != ACM1) return;
        ldrh(16, R(SR));
        uint32_t* skip = tbzX(16, 14);
        e.sbfm(16, v, 15, 15); strh(16, R(ACH0 + (reg - ACM0))); strh(a64::ZR, R(ACL0 + (reg - ACM0)));
        here14(skip);
    }
    void writeReg(uint32_t reg, int v) { // not for the stack registers
        if (reg == ACH0 || reg == ACH0 + 1) { e.sxtb(16, v); strh(16, R(reg)); }
        else if (reg == CR || reg == PRODH) { e.andImm(16, v, 0xFFu); strh(16, R(reg)); }
        else strh(v, R(reg));
        extendAcc(reg, v);
    }

    // ---- address registers ----
    void incAr(uint32_t a) {
        ldrh(0, R(a)); ldrh(1, R(WR0 + a)); e.addi(2, 0, 1); e.eor(3, 2, 0);
        e.orrImm(4, 1, 1u); e.lsl(4, 4, 1); e.sub(5, 2, 1); e.subi(5, 5, 1);
        e.cmp(3, 4); e.csel(2, 5, 2, a64::HI); strh(2, R(a));
    }
    void decAr(uint32_t a) { e.movx(0, 19); e.movz(1, a); call(reinterpret_cast<const void*>(&H_DecAr)); strh(0, R(a)); }
    void addAr(uint32_t a, uint32_t ixReg) { e.movx(0, 19); e.movz(1, a); e.movz(2, ixReg); call(reinterpret_cast<const void*>(&H_AddAr)); strh(0, R(a)); }
    void subAr(uint32_t a, uint32_t ixReg) { e.movx(0, 19); e.movz(1, a); e.movz(2, ixReg); call(reinterpret_cast<const void*>(&H_SubAr)); strh(0, R(a)); }
    void stepAr(uint32_t a, bool byIndex) { if (byIndex) addAr(a, IX0 + a); else incAr(a); }
    void arMode(uint32_t a, uint32_t mode) { if (mode == 1) decAr(a); else if (mode == 2) incAr(a); else if (mode == 3) addAr(a, IX0 + a); }

    // ---- extended opcodes ----
    struct Pending { uint32_t reg; int host; };
    Pending pend[2];
    int pendN = 0;
    void pendFrom0(uint32_t reg) { int h = 23 + pendN; e.mov(h, 0); pend[pendN++] = { reg, h }; }
    void extPre(uint32_t ext) {
        pendN = 0;
        if (ext >= 0xC0u) {
            const uint32_t s = ext & 3u;
            uint32_t sreg, reg0, reg1;
            if (s == 3) { sreg = (ext >> 5) & 1u; const uint32_t rreg = (ext >> 4) & 1u; reg0 = AXH0 + rreg; reg1 = AXL0 + rreg; }
            else { sreg = s; reg0 = AXL0 + ((ext >> 5) & 1u) * 2u; reg1 = AXL1 + ((ext >> 4) & 1u) * 2u; }
            ldrh(1, R(sreg)); dread(); pendFrom0(reg0);
            ldrh(1, R(3)); dread(); pendFrom0(reg1);
            stepAr(sreg, ext & 4u); stepAr(3, ext & 8u);
        } else if (ext >= 0x80u) {
            const uint32_t dreg = AXL0 + ((ext >> 4) & 3u), acm = ACM0 + (ext & 1u);
            const uint32_t storeAr = (ext & 2u) ? 0u : 3u, loadAr = (ext & 2u) ? 3u : 0u;
            readRegSat(acm); e.mov(2, 0); ldrh(1, R(storeAr)); dwrite();
            ldrh(1, R(loadAr)); dread(); pendFrom0(dreg);
            stepAr(0, ext & 4u); stepAr(3, ext & 8u);
        } else if (ext >= 0x40u) {
            const uint32_t dreg = AXL0 + ((ext >> 3) & 7u), s = ext & 3u;
            ldrh(1, R(s)); dread(); pendFrom0(dreg);
            stepAr(s, ext & 4u);
        } else if (ext >= 0x20u) {
            const uint32_t sreg = ACL0 + ((ext >> 3) & 3u), d = ext & 3u;
            readRegSat(sreg); e.mov(2, 0); ldrh(1, R(d)); dwrite();
            stepAr(d, ext & 4u);
        } else if (ext >= 0x10u) {
            readRegSat(ACL0 + (ext & 3u)); pendFrom0(AXL0 + ((ext >> 2) & 3u));
        } else {
            const uint32_t reg = ext & 3u;
            switch (ext >> 2) {
            case 1: decAr(reg); break;
            case 2: incAr(reg); break;
            case 3: addAr(reg, IX0 + reg); break;
            default: break;
            }
        }
    }
    void extPost() {
        for (int i = 0; i < pendN; i++) { strh(pend[i].host, R(pend[i].reg)); extendAcc(pend[i].reg, pend[i].host); }
        pendN = 0;
    }

    // ---- classification ----
    static Kind Classify(uint16_t op) {
        const uint32_t hi = op >> 12;
        if (hi >= 3) {
            if (hi == 3 && (op & 0x80u) && ((op >> 9) & 7u) >= 2) return kFallback; // shifts by a register
            return kNative;
        }
        if (hi == 2) return kNative;
        if (hi == 1) {
            const uint32_t sub = (op >> 8) & 15u;
            if (sub <= 1 || sub == 7) return kControl;
            if (sub == 8 || sub == 9) return IsStackReg(op & 31u) ? kFallback : kNative;
            if (sub == 0xA || sub == 0xB) return IsStackReg(op & 31u) ? kFallback : kNative;
            if (sub >= 0xC) return (IsStackReg(op & 31u) || IsStackReg((op >> 5) & 31u)) ? kFallback : kNative;
            return kNative;
        }
        if (op < 0x0200u) {
            if ((op & 0xFFE0u) == 0x0040u || (op & 0xFFE0u) == 0x0060u || op == 0x0021u) return kControl;
            if ((op & 0xFFE0u) == 0x0080u || (op & 0xFFE0u) == 0x00C0u || (op & 0xFFE0u) == 0x00E0u) return IsStackReg(op & 31u) ? kFallback : kNative;
            return kNative;
        }
        if (op < 0x0400u) {
            switch ((op >> 4) & 15u) {
            case 0x0: case 0x2: case 0x4: case 0x6: case 0x8: case 0xA: return kNative;
            case 0x7: case 0x9: case 0xB: case 0xD: case 0xF: return kControl;
            case 0xC: return ((op & 15u) == 0xAu || (op & 15u) == 0xBu) ? kFallback : kNative;
            default: return kFallback;
            }
        }
        return kNative;
    }
    static Fx FlagEffect(uint16_t op, Kind kind) {
        if (kind != kNative) return fxRead;
        const uint32_t hi = op >> 12;
        if (hi >= 3) {
            const uint32_t low = (op >> 8) & 7u;
            switch (hi) {
            case 3: case 4: case 5: case 6: case 7: return fxWrite;
            case 8: { const uint32_t sub = (op >> 8) & 15u; return (sub == 1 || sub == 9 || sub == 2 || sub == 5 || sub == 6 || sub == 7) ? fxWrite : fxNone; }
            case 9: case 0xA: case 0xB: case 0xC: case 0xD: return (low == 1 || (low >> 1) != 0) ? fxWrite : fxNone;
            case 0xE: return fxNone;
            default: { const uint32_t sel = (op >> 9) & 7u; return (sel == 1 || sel == 3) ? fxNone : fxWrite; }
            }
        }
        if (hi == 2) return fxNone;
        if (hi == 1) {
            const uint32_t sub = (op >> 8) & 15u;
            if (sub == 4 || sub == 5) return fxWrite;
            if (sub == 8 || sub == 9) return (op & 31u) == SR ? fxRead : fxNone;
            if (sub == 0xA || sub == 0xB) return (op & 31u) == SR ? fxRead : fxNone;
            if (sub >= 0xC) return ((op & 31u) == SR || ((op >> 5) & 31u) == SR) ? fxRead : fxNone;
            return fxNone;
        }
        if (op < 0x0200u) {
            if ((op & 0xFFE0u) == 0x0080u || (op & 0xFFE0u) == 0x00C0u || (op & 0xFFE0u) == 0x00E0u) return (op & 31u) == SR ? fxRead : fxNone;
            return fxNone;
        }
        if (op < 0x0400u) {
            const uint32_t sub = (op >> 4) & 15u;
            return (sub == 0xA || sub == 0xC) ? fxNone : fxWrite;
        }
        if (op < 0x0800u) return fxWrite;
        return fxNone;
    }

    // ---- one native instruction ----
    void emitNative(const Insn& in) {
        const uint16_t op = in.op;
        const uint32_t hi = op >> 12;
        const bool live = in.flagsLive;
        if (hi >= 3) {
            const uint32_t d = (op >> 8) & 1u;
            extPre(hi == 3 ? (op & 0x7Fu) : (op & 0xFFu));
            auto logic = [&](int v) { // v: new 16-bit middle word of acc d
                strh(v, R(ACM0 + d));
                if (!live) return;
                e.mov(6, v);
                loadAcc(1, d); e.sxtw(2, 1); e.cmpx(2, 1); e.cset(11, a64::NE);
                flags16(6, 11);
            };
            auto operand = [&](uint32_t sel) { // x1 = second operand of the add/sub/move rows
                if (sel < 4) { ldrshx(1, R(AXL0 + sel)); lslx(1, 1, 16); }
                else if (sel < 6) loadAx(1, sel - 4);
                else if (sel == 6) loadAcc(1, 1 - d);
                else loadProd(1);
            };
            auto mulRow = [&](uint32_t r, uint32_t low) { // x6 = new product; finish the ..MVZ/..AC/..MV forms
                switch (low >> 1) {
                case 1: prodRound(2); storeProd(6); setAccFlags(r, 2, live); break;
                case 2: loadAcc(2, r); loadProd(3); e.addx(2, 2, 3); storeProd(6); setAccFlags(r, 2, live); break;
                case 3: loadProd(2); storeProd(6); setAccFlags(r, 2, live); break;
                default: storeProd(6); break;
                }
            };
            auto mulSel = [&](uint32_t s, uint32_t t) {
                const uint32_t a = s ? AXH0 : AXL0, b = t ? AXH1 : AXL1;
                if (!s && !t) emitMul(6, a, b, 1);
                else if (!s && t) emitMul(6, a, b, 2);
                else if (s && !t) emitMul(6, b, a, 2);
                else emitMul(6, a, b, 0);
            };
            switch (hi) {
            case 0x3:
                if (!(op & 0x80u)) {
                    const uint32_t s = (op >> 9) & 1u;
                    ldrh(0, R(ACM0 + d));
                    switch ((op >> 10) & 3u) {
                    case 0: ldrh(1, R(AXH0 + s)); e.eor(0, 0, 1); break;
                    case 1: ldrh(1, R(AXH0 + s)); e.and_(0, 0, 1); break;
                    case 2: ldrh(1, R(AXH0 + s)); e.orr(0, 0, 1); break;
                    default: ldrh(1, R(ACM0 + (1 - d))); if (op & 0x200u) e.orr(0, 0, 1); else e.and_(0, 0, 1); break;
                    }
                    logic(0);
                } else {
                    ldrh(0, R(ACM0 + d));
                    if (((op >> 9) & 7u) == 0) { ldrh(1, R(ACM0 + (1 - d))); e.eor(0, 0, 1); }
                    else { e.mvn(0, 0); e.andImm(0, 0, 0xFFFFu); }
                    logic(0);
                }
                break;
            case 0x4: case 0x5:
                operand((op >> 9) & 7u);
                addSub(d, hi == 5, true, live);
                break;
            case 0x6:
                operand((op >> 9) & 7u);
                setAccFlags(d, 1, live);
                break;
            case 0x7:
                switch ((op >> 9) & 7u) {
                case 0: case 1: ldrh(1, R(AXL0 + ((op >> 9) & 1u))); addSub(d, false, true, live); break;
                case 2: e.movz(1, 1, 1); addSub(d, false, true, live); break;
                case 3: e.movz(1, 1); addSub(d, false, true, live); break;
                case 4: e.movz(1, 1, 1); addSub(d, true, true, live); break;
                case 5: e.movz(1, 1); addSub(d, true, true, live); break;
                case 6: loadAcc(1, d); negx(1, 1); setAccFlags(d, 1, live); break;
                default: loadProd(1); negx(1, 1); setAccFlags(d, 1, live); break;
                }
                break;
            case 0x8: {
                const uint32_t sub = (op >> 8) & 15u;
                switch (sub) {
                case 0x1: case 0x9: e.movz(1, 0); setAccFlags((op >> 11) & 1u, 1, live); break;
                case 0x2: loadAcc(1, 1); addSub(0, true, false, live); break;
                case 0x4: e.movz(1, 0); storeProd(1); break;
                case 0x5: if (live) { loadProd(1); flags64(1); } break;
                case 0x6: case 0x7: if (live) { ldrh(6, R(AXH0 + (sub & 1u))); flags16(6); } break;
                case 0xA: case 0xB: case 0xC: case 0xD: case 0xE: case 0xF: {
                    const uint32_t bit = (sub <= 0xB) ? 0x2000u : (sub <= 0xD) ? 0x8000u : 0x4000u;
                    ldrh(0, R(SR)); e.movz(1, bit);
                    if (sub & 1u) e.orr(0, 0, 1); else e.bic(0, 0, 1);
                    strh(0, R(SR));
                    break;
                }
                default: break;
                }
                break;
            }
            case 0x9: case 0xA: case 0xB: case 0xC: case 0xD: {
                const uint32_t low = (op >> 8) & 7u, sbit = (op >> 11) & 1u;
                if (low == 1) {
                    if (hi == 0x9) { loadAcc(1, sbit); asrx(1, 1, 16); setAccFlags(sbit, 1, live); }
                    else if (hi == 0xA) { loadAcc(1, sbit); cmpx0(1); negx(2, 1); cselx(1, 2, 1, a64::LT); setAccFlags(sbit, 1, live); }
                    else if (hi == 0xB) { if (live) { loadAcc(1, sbit); flags64(1); } }
                    else { ldrshx(1, R(AXH0 + ((op >> 12) & 1u))); lslx(1, 1, 16); addSub(sbit, true, false, live); }
                    break;
                }
                if (hi == 0x9) emitMul(6, AXL0 + sbit, AXH0 + sbit, 0);
                else if (hi == 0xA || hi == 0xB) mulSel((op >> 12) & 1u, (op >> 11) & 1u);
                else emitMul(6, ACM0 + ((op >> 12) & 1u), AXH0 + ((op >> 11) & 1u), 0);
                mulRow(d, low);
                break;
            }
            case 0xE: {
                const uint32_t s = (op >> 9) & 1u, t = (op >> 8) & 1u;
                if (op & 0x0800u) emitMul(6, ACM0 + s, AXH0 + t, 0);
                else emitMul(6, s ? AXH0 : AXL0, t ? AXH1 : AXL1, 0);
                loadProd(2);
                if (op & 0x0400u) subx(2, 2, 6); else e.addx(2, 2, 6);
                storeProd(2);
                break;
            }
            default:
                switch ((op >> 9) & 7u) {
                case 0: loadAcc(1, d); lslx(1, 1, 16); setAccFlags(d, 1, live); break;
                case 1: case 3:
                    emitMul(6, AXL0 + d, AXH0 + d, 0); loadProd(2);
                    if (((op >> 9) & 7u) == 3) subx(2, 2, 6); else e.addx(2, 2, 6);
                    storeProd(2);
                    break;
                case 2: loadAcc(1, d); ubfxx(1, 1, 16, 24); setAccFlags(d, 1, live); break;
                case 4: case 5: {
                    prodRound(0);
                    loadAx(1, (op >> 9) & 1u); lsrx(1, 1, 16); lslx(1, 1, 16);
                    e.addx(2, 0, 1); storeAcc(d, 2);
                    if (live) { sext40(2, 2); e.cmpx(0, 2); e.cset(3, a64::HI); flags64(2, 3); }
                    break;
                }
                case 6: loadAcc(1, d); roundTo16(1); setAccFlags(d, 1, live); break;
                default: prodRound(1); setAccFlags(d, 1, live); break;
                }
                break;
            }
            extPost();
            return;
        }
        if (hi == 2) { // LRS / SRS
            const uint32_t reg = AXL0 + ((op >> 8) & 7u);
            if (op & 0x0800u) {
                readRegSat(reg); e.mov(2, 0);
                ldrh(1, R(CR)); e.lsl(1, 1, 8); e.movz(16, op & 0xFFu); e.orr(1, 1, 16); e.andImm(1, 1, 0xFFFFu);
                dwrite();
            } else {
                ldrh(1, R(CR)); e.lsl(1, 1, 8); e.movz(16, op & 0xFFu); e.orr(1, 1, 16); e.andImm(1, 1, 0xFFFFu);
                dread();
                writeReg(reg, 0);
            }
            return;
        }
        if (hi == 1) {
            const uint32_t sub = (op >> 8) & 15u;
            switch (sub) {
            case 0x2: case 0x3:
                ldrh(0, R(SR)); e.movz(1, 1u << (6u + (op & 7u)));
                if (sub == 3) e.orr(0, 0, 1); else e.bic(0, 0, 1);
                strh(0, R(SR));
                break;
            case 0x4: case 0x5: {
                const uint32_t r = (op >> 8) & 1u, kind = (op >> 6) & 3u, imm = op & 0x3Fu;
                loadAcc(1, r);
                if (kind == 0 || kind == 2) lslx(1, 1, imm);
                else {
                    const uint32_t sh = imm ? 0x40u - imm : 0u;
                    if (kind == 1) { ubfxx(1, 1, 0, 40); lsrx(1, 1, sh); } else asrx(1, 1, sh);
                }
                setAccFlags(r, 1, live);
                break;
            }
            case 0x6: // SI
                e.movz(1, uint16_t(int16_t(int8_t(op & 0xFFu)))); e.movz(2, in.imm);
                dwrite();
                break;
            case 0x8: case 0x9: { // LRR family
                const uint32_t s = (op >> 5) & 3u, dreg = op & 31u, mode = (op >> 7) & 3u;
                ldrh(1, R(s)); dread();
                writeReg(dreg, 0);
                arMode(s, mode);
                break;
            }
            case 0xA: case 0xB: { // SRR family
                const uint32_t dreg = (op >> 5) & 3u, s = op & 31u, mode = (op >> 7) & 3u;
                readRegSat(s); e.mov(2, 0);
                ldrh(1, R(dreg)); dwrite();
                arMode(dreg, mode);
                break;
            }
            default: { // MRR
                const uint32_t dreg = (op >> 5) & 31u, s = op & 31u;
                readRegSat(s);
                writeReg(dreg, 0);
                break;
            }
            }
            return;
        }
        if (op < 0x0200u) {
            const uint32_t reg = op & 31u;
            if ((op & 0xFFE0u) == 0x0080u) { e.movz(0, in.imm); writeReg(reg, 0); }
            else if ((op & 0xFFE0u) == 0x00C0u) { e.movz(1, in.imm); dread(); writeReg(reg, 0); }
            else if ((op & 0xFFE0u) == 0x00E0u) { readRegSat(reg); e.mov(2, 0); e.movz(1, in.imm); dwrite(); }
            else if ((op & 0xFFFCu) == 0x0004u) decAr(op & 3u);
            else if ((op & 0xFFFCu) == 0x0008u) incAr(op & 3u);
            else if ((op & 0xFFFCu) == 0x000Cu) subAr(op & 3u, IX0 + (op & 3u));
            else if ((op & 0xFFF0u) == 0x0010u) addAr(op & 3u, IX0 + ((op >> 2) & 3u));
            return; // everything else in this range does nothing
        }
        if (op < 0x0400u) {
            const uint32_t r = (op >> 8) & 1u, sub = (op >> 4) & 15u;
            auto logicImm = [&]() { // w0 = new middle word of acc r
                strh(0, R(ACM0 + r));
                if (!live) return;
                e.mov(6, 0);
                loadAcc(1, r); e.sxtw(2, 1); e.cmpx(2, 1); e.cset(11, a64::NE);
                flags16(6, 11);
            };
            auto setLz = [&](a64::Cond whenSet) { // after a compare
                ldrh(0, R(SR)); e.orrImm(1, 0, 0x40u); e.andImm(0, 0, 0xFFBFu);
                e.csel(0, 1, 0, whenSet); strh(0, R(SR));
            };
            switch (sub) {
            case 0x0: e.movi64(1, uint64_t(int64_t(int16_t(in.imm)) << 16)); addSub(r, false, true, live); break;
            case 0x2: ldrh(0, R(ACM0 + r)); e.movz(1, in.imm); e.eor(0, 0, 1); logicImm(); break;
            case 0x4: ldrh(0, R(ACM0 + r)); e.movz(1, in.imm); e.and_(0, 0, 1); logicImm(); break;
            case 0x6: ldrh(0, R(ACM0 + r)); e.movz(1, in.imm); e.orr(0, 0, 1); logicImm(); break;
            case 0x8: e.movi64(1, uint64_t(int64_t(int16_t(in.imm)) << 16)); addSub(r, true, false, live); break;
            case 0xA: ldrh(2, R(ACM0 + r)); e.movz(3, in.imm); e.and_(2, 2, 3); e.cmpi(2, 0); setLz(a64::EQ); break;
            default:  ldrh(2, R(ACM0 + r)); e.movz(3, in.imm); e.and_(2, 2, 3); e.cmp(2, 3); setLz(a64::EQ); break; // ANDCF
            }
            return;
        }
        if (op < 0x0800u) { // ADDIS / CMPIS
            const uint32_t r = (op >> 8) & 1u;
            e.movi64(1, uint64_t(int64_t(int8_t(op & 0xFFu)) << 16));
            if (op < 0x0600u) addSub(r, false, true, live); else addSub(r, true, false, live);
            return;
        }
        // LRIS
        e.movz(0, uint16_t(int16_t(int8_t(op & 0xFFu))));
        writeReg(AXL0 + ((op >> 8) & 7u), 0);
    }

    // ---- block exits ----
    void exitTo(uint32_t count) { if (count) e.subix(22, 22, count); e.bto(exitStub); }
    void exitConst(uint16_t pc, uint32_t count) { e.movz(0, pc); strh(0, offPc, 19); exitTo(count); }
    // The loop stack is checked after the instruction whose last word is at `last`.
    void loopCheck(uint16_t last, uint16_t next, uint16_t head, uint32_t* headCode, uint32_t count, bool backEdge) {
        if (last == 0) { exitConst(next, count); return; }
        e.ldrb(0, 19, offSp + 2); e.addix(1, 19, offStack + 2u * 64u); ldrhIdx(2, 1, 0);
        e.movz(3, last); e.cmp(2, 3);
        uint32_t* noLoop1 = bcc(a64::NE);
        e.ldrb(4, 19, offSp + 3); e.addix(5, 19, offStack + 3u * 64u); ldrhIdx(6, 5, 4);
        uint32_t* noLoop2 = cbz(6);
        e.subi(6, 6, 1); strhIdx(6, 5, 4);
        uint32_t* loopDone = cbz(6);
        e.ldrb(7, 19, offSp + 0); e.addix(8, 19, offStack); ldrhIdx(9, 8, 7);
        strh(9, offPc, 19);
        if (backEdge) {
            e.movz(3, head); e.cmp(9, 3);
            uint32_t* other = bcc(a64::NE);
            subsix(22, 22, count);
            e.bcond(a64::GT, headCode - e.p);
            e.bto(exitStub);
            here19(other);
        }
        exitTo(count);
        here19(loopDone);
        for (uint32_t k : { 0u, 2u, 3u }) { e.ldrb(0, 19, offSp + k); e.subi(0, 0, 1); e.andImm(0, 0, 31u); e.strb(0, 19, offSp + k); }
        here19(noLoop1);
        here19(noLoop2);
        exitConst(next, count);
    }

    // ---- compile ----
    uint32_t* Compile(uint16_t start) {
        if (size_t(limit - cur) < 16384) return nullptr; // caller flushes
        std::vector<Insn> ins;
        uint16_t pc = start;
        bool endsControl = false, endsLoop = false;
        while (ins.size() < kMaxBlock) {
            Insn in{};
            in.pc = pc; in.op = c.Code(pc); in.size = uint8_t(InsnSize(in.op));
            in.imm = in.size == 2 ? c.Code(uint16_t(pc + 1)) : 0;
            in.kind = Classify(in.op);
            in.fx = FlagEffect(in.op, in.kind);
            ins.push_back(in);
            pc = uint16_t(pc + in.size);
            if (in.kind == kControl) { endsControl = true; break; }
            if (loopEnd[uint16_t(pc - 1)]) { endsLoop = true; break; }
        }
        for (size_t i = 0; i < ins.size(); i++) {
            bool liveFlags = true;
            for (size_t j = i + 1; j < ins.size(); j++) {
                if (ins[j].fx == fxRead) break;
                if (ins[j].fx == fxWrite) { liveFlags = false; break; }
            }
            ins[i].flagsLive = liveFlags;
        }
        pthread_jit_write_protect_np(0);
        e.p = cur;
        uint32_t* head = e.p;
        const uint32_t count = uint32_t(ins.size());
        for (const Insn& in : ins) {
            if (in.kind == kNative) emitNative(in);
            else { e.movx(0, 19); e.movz(1, in.pc); call(reinterpret_cast<const void*>(&H_Interp)); }
        }
        const Insn& lastIn = ins.back();
        if (endsControl || lastIn.kind != kNative) exitTo(count); // the interpreter set pc and did the loop check
        else if (endsLoop) loopCheck(uint16_t(pc - 1), pc, start, head, count, !verify);
        else exitConst(pc, count);
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(cur, size_t(reinterpret_cast<uint8_t*>(e.p) - reinterpret_cast<uint8_t*>(cur)));
        cur = e.p;
        table[start] = head;
        blockLen[start] = uint8_t(count);
        verifyLeft[start] = 200;
        blocks++;
        return head;
    }

    void Flush() {
        std::fill(table.begin(), table.end(), nullptr);
        std::fill(loopEnd.begin(), loopEnd.end(), 0);
        cur = exitStub + 16;
        // Loop ends are pushed by BLOOP/BLOOPI (their operand) and LOOP/LOOPI (the next instruction). Every
        // word is treated as a possible instruction: a wrong guess only costs an extra check.
        const uint32_t n = uint32_t(c.iram_.size());
        for (uint32_t a = 0; a < n; a++) {
            const uint16_t op = c.iram_[a];
            if ((op & 0xFFE0u) == 0x0060u || (op & 0xFF00u) == 0x1100u) loopEnd[c.Code(uint16_t(a + 1))] = 1;
            if ((op & 0xFFE0u) == 0x0040u || (op & 0xFF00u) == 0x1000u) loopEnd[uint16_t(a + 1)] = 1;
        }
    }

    bool Init() {
        if (debug::Value("jit.off") || debug::Value("jit.dsp.off")) return false;
        verify = debug::Value("jit.dsp.verify") != nullptr;
        stats = debug::Value("jit.stats") != nullptr;
        const uint8_t* self = reinterpret_cast<const uint8_t*>(&c);
        offPc = uint32_t(reinterpret_cast<const uint8_t*>(&c.pc_) - self);
        offSp = uint32_t(reinterpret_cast<const uint8_t*>(&c.sp_[0]) - self);
        offStack = uint32_t(reinterpret_cast<const uint8_t*>(&c.stack_[0][0]) - self);
        if (offPc > 8000u || (offPc & 1u) || offSp + 4u > 4000u || offStack + 256u > 4000u) return false;
        void* mem = mmap(nullptr, kCodeSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (mem == MAP_FAILED) return false;
        base = static_cast<uint32_t*>(mem);
        limit = base + kCodeSize / 4u;
        pthread_jit_write_protect_np(0);
        e.p = base;
        // enter(core, r, dram, budget, code)
        e.stp_pre(29, 30, a64::SP, -64); e.stp(19, 20, a64::SP, 16); e.stp(21, 22, a64::SP, 32); e.stp(23, 24, a64::SP, 48);
        e.movx(19, 0); e.movx(20, 1); e.movx(21, 2); e.movx(22, 3); e.br(4);
        exitStub = e.p;
        e.movx(0, 22);
        e.ldp(23, 24, a64::SP, 48); e.ldp(21, 22, a64::SP, 32); e.ldp(19, 20, a64::SP, 16); e.ldp_post(29, 30, a64::SP, 64);
        e.ret();
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(base, 256);
        enter = reinterpret_cast<int64_t (*)(DspCore*, uint16_t*, uint16_t*, int64_t, uint32_t*)>(base);
        Flush();
        ok = true;
        std::printf("[JIT] audio DSP arm64 recompiler ready%s\n", verify ? " (verifying every block against the interpreter)" : "");
        return true;
    }

    // Runs the block in the interpreter and in compiled code from the same state and compares.
    void VerifyRun(uint16_t pc, uint32_t* fn) {
        struct Snap { uint16_t r[32]; uint16_t pc; uint16_t stack[4][32]; uint8_t sp[4]; std::vector<uint16_t> dram; };
        auto take = [&](Snap& s) { std::memcpy(s.r, c.r_, sizeof s.r); s.pc = c.pc_; std::memcpy(s.stack, c.stack_, sizeof s.stack); std::memcpy(s.sp, c.sp_, sizeof s.sp); s.dram = c.dram_; };
        auto put = [&](const Snap& s) { std::memcpy(c.r_, s.r, sizeof s.r); c.pc_ = s.pc; std::memcpy(c.stack_, s.stack, sizeof s.stack); std::memcpy(c.sp_, s.sp, sizeof s.sp); c.dram_ = s.dram; };
        static Snap before, interp;
        take(before);
        c.hwTouched_ = false;
        const uint32_t n = blockLen[pc];
        for (uint32_t i = 0; i < n && c.running_; i++) c.Step();
        if (c.hwTouched_ || !c.running_) return; // hardware side effects cannot be replayed; keep this result
        take(interp);
        put(before);
        enter(&c, c.r_, c.dram_.data(), 1 << 20, fn);
        verifyLeft[pc]--;
        const bool same = !std::memcmp(c.r_, interp.r, sizeof interp.r) && c.pc_ == interp.pc && !std::memcmp(c.stack_, interp.stack, sizeof interp.stack) &&
                          !std::memcmp(c.sp_, interp.sp, sizeof interp.sp) && c.dram_ == interp.dram;
        if (same) return;
        if (mismatches++ < 40) {
            std::printf("[DSPJIT] MISMATCH in block %04x (%u instructions):\n", pc, n);
            uint16_t a = pc;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t sz; uint16_t code[2] = { c.Code(a), c.Code(uint16_t(a + 1)) };
                std::printf("    %04x: %04x %s\n", a, code[0], DspCore::Disassemble(code, a, sz).c_str());
                a = uint16_t(a + InsnSize(code[0]));
            }
            static const char* names[32] = { "ar0", "ar1", "ar2", "ar3", "ix0", "ix1", "ix2", "ix3", "wr0", "wr1", "wr2", "wr3", "st0", "st1", "st2", "st3",
                "ac0.h", "ac1.h", "cr", "sr", "prod.l", "prod.m1", "prod.h", "prod.m2", "ax0.l", "ax1.l", "ax0.h", "ax1.h", "ac0.l", "ac1.l", "ac0.m", "ac1.m" };
            for (int i = 0; i < 32; i++) if (c.r_[i] != interp.r[i]) std::printf("    %s: before %04x, interpreter %04x, compiled %04x\n", names[i], before.r[i], interp.r[i], c.r_[i]);
            if (c.pc_ != interp.pc) std::printf("    pc: interpreter %04x, compiled %04x\n", interp.pc, c.pc_);
            if (std::memcmp(c.sp_, interp.sp, sizeof interp.sp) || std::memcmp(c.stack_, interp.stack, sizeof interp.stack)) std::printf("    stacks differ\n");
            int shown = 0;
            for (uint32_t i = 0; i < 0x10000u && shown < 6; i++) if (c.dram_[i] != interp.dram[i]) { std::printf("    data[%04x]: before %04x, interpreter %04x, compiled %04x\n", i, before.dram[i], interp.dram[i], c.dram_[i]); shown++; }
            std::printf("    registers before:"); for (int i = 0; i < 32; i++) std::printf(" %s=%04x", names[i], before.r[i]); std::printf("\n");
            std::fflush(stdout);
        }
        put(interp);
    }

    // Runs compiled code for about `budget` instructions. Returns how many ran.
    uint32_t Run(int64_t budget) {
        const int64_t start = budget;
        while (budget > 0 && c.running_.load(std::memory_order_relaxed) && !c.halted_) {
            if (c.pendingExc_) c.CheckExceptions();
            if (c.idle_.load(std::memory_order_relaxed)) break;
            if (c.jitFlush_) { c.jitFlush_ = false; Flush(); }
            const uint16_t pc = c.pc_;
            uint32_t* fn = table[pc];
            if (!fn) {
                fn = Compile(pc);
                if (!fn) { Flush(); fn = Compile(pc); }
            }
            if (verify && verifyLeft[pc]) { VerifyRun(pc, fn); budget -= blockLen[pc]; }
            else budget = enter(&c, c.r_, c.dram_.data(), budget, fn);
        }
        if (stats) { ran += uint64_t(start - budget); if (ran > 300000000ull) { ran = 0; PrintStats(); } }
        return uint32_t(start - budget);
    }

    void PrintStats() {
        std::vector<uint32_t> idx(65536);
        uint64_t total = 0;
        for (uint32_t i = 0; i < 65536; i++) { idx[i] = i; total += fallbackHist[i]; }
        std::partial_sort(idx.begin(), idx.begin() + 16, idx.end(), [&](uint32_t x, uint32_t y) { return fallbackHist[x] > fallbackHist[y]; });
        std::printf("[DSPJIT] %llu blocks, %llu interpreter fallbacks; most frequent:", (unsigned long long)blocks, (unsigned long long)total);
        for (int i = 0; i < 16 && fallbackHist[idx[i]]; i++) {
            uint32_t sz; uint16_t code[2] = { uint16_t(idx[i]), 0 };
            std::printf(" [%s %.1f%%]", DspCore::Disassemble(code, 0, sz).c_str(), 100.0 * fallbackHist[idx[i]] / double(total ? total : 1));
        }
        std::printf("\n");
        std::fill(fallbackHist.begin(), fallbackHist.end(), 0);
    }
};

bool DspCore::JitInit() {
    jit_ = new DspJit(*this);
    if (!jit_->Init()) { delete jit_; jit_ = nullptr; return false; }
    return true;
}
uint32_t DspCore::JitRun(int64_t budget) { return jit_->Run(budget); }

} // namespace console
