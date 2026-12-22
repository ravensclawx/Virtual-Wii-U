// x86-64 recompiler for the audio DSP, emitted with Xbyak (a port of the arm64 one at macos-final).
//
// Straight-line runs of DSP instructions are compiled to host code. Everything that carries the mixing
// load (accumulator arithmetic, multiplies, the "extended" load/store halves of an opcode, register and
// memory moves, and the loop back-edge) is emitted natively; control flow and rarely used forms are run
// by calling the interpreter for that one instruction, which keeps the two exactly in step.
//
// Registers stay in memory (they are 16-bit halves of 40-bit values, and the hot loops are short), so a
// block needs no state write-back and can be left at any instruction.
//
//   rbx DspCore*     r12 &r_[0]     r13 data memory     r14 instructions left in this time slice
//   r15d/ebp values an extended opcode loaded, written to their registers after the main operation
//   rax rcx rdx rsi rdi r8 r9: working values; r10 r11: temporaries of the emitting helpers below
//
// jit.dsp.off=1 uses the interpreter. jit.dsp.verify=1 runs every block in both and compares.
#include "debug/switches.h"
#include "cpu/dsp/dsp.h"

#include <xbyak/xbyak.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace console {

namespace {
using namespace Xbyak;
using namespace Xbyak::util;

enum : uint32_t {
    AR0 = 0, IX0 = 4, WR0 = 8, ST0 = 12, ACH0 = 16, CR = 18, SR = 19,
    PRODL = 20, PRODM = 21, PRODH = 22, PRODM2 = 23,
    AXL0 = 24, AXL1 = 25, AXH0 = 26, AXH1 = 27, ACL0 = 28, ACL1 = 29, ACM0 = 30, ACM1 = 31,
};
constexpr size_t kCodeSize = 8u << 20;
constexpr uint32_t kMaxBlock = 48;

#if defined(_WIN32)
const Reg64 A0 = rcx, A1 = rdx, A2 = r8, A3 = r9;
#else
const Reg64 A0 = rdi, A1 = rsi, A2 = rdx, A3 = rcx;
#endif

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

void* AllocCode() {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, kCodeSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
#else
    void* m = mmap(nullptr, kCodeSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return m == MAP_FAILED ? nullptr : m;
#endif
}
} // namespace

struct DspJit : CodeGenerator {
    DspCore& c;
    const uint8_t* exitStub = nullptr;
    size_t codeStart = 0;
    int64_t (*enter)(DspCore*, uint16_t*, int64_t, const void*) = nullptr;
    std::vector<const uint8_t*> table = std::vector<const uint8_t*>(65536, nullptr);
    std::vector<uint8_t> blockLen = std::vector<uint8_t>(65536, 0);
    std::vector<uint8_t> verifyLeft = std::vector<uint8_t>(65536, 0);
    std::vector<uint8_t> loopEnd = std::vector<uint8_t>(65536, 0);
    std::vector<uint32_t> fallbackHist = std::vector<uint32_t>(65536, 0);
    bool verify = false, stats = false;
    int32_t offPc = 0, offSp = 0, offStack = 0, offR = 0;
    uint64_t blocks = 0, mismatches = 0, ran = 0;

    DspJit(DspCore& core, void* mem) : CodeGenerator(kCodeSize, mem), c(core) {}

    // ---- helpers the generated code calls (32-bit returns: the upper half of eax is then defined) ----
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

    Address W(uint32_t reg) { return word[r12 + int(reg * 2u)]; }
    Address B(uint32_t reg) { return byte[r12 + int(reg * 2u)]; }
    void callFn(const void* fn) { mov(rax, uint64_t(reinterpret_cast<uintptr_t>(fn))); call(rax); }
    // Calls clobber every working register; only rbx, r12-r15 and rbp survive them.
    void callConst(const void* fn, uint32_t a, uint32_t b = 0) { mov(A0, rbx); mov(A1.cvt32(), a); mov(A2.cvt32(), b); callFn(fn); }

    // ---- register groups ----
    void sext40(const Reg64& d) { shl(d, 24); sar(d, 24); }
    void loadAcc(const Reg64& d, uint32_t i) { // sign-extended 40-bit accumulator
        movzx(d.cvt32(), W(ACL0 + i)); movzx(r11d, W(ACM0 + i)); shl(r11, 16); or_(d, r11);
        movsx(r11, B(ACH0 + i)); shl(r11, 32); or_(d, r11);
    }
    void storeAcc(uint32_t i, const Reg64& s) {
        mov(W(ACL0 + i), s.cvt16()); mov(r11, s); shr(r11, 16); mov(W(ACM0 + i), r11w);
        mov(r11, s); shr(r11, 32); movsx(r11d, r11b); mov(W(ACH0 + i), r11w);
    }
    void loadAx(const Reg64& d, uint32_t i) { movzx(d.cvt32(), W(AXL0 + i)); movsx(r11, W(AXH0 + i)); shl(r11, 16); or_(d, r11); }
    void loadProd(const Reg64& d) {
        movzx(d.cvt32(), W(PRODL)); movzx(r11d, W(PRODM)); movzx(r10d, W(PRODM2)); add(r11, r10);
        shl(r11, 16); add(d, r11); movsx(r11, B(PRODH)); shl(r11, 32); add(d, r11); sext40(d);
    }
    void storeProd(const Reg64& s) {
        mov(W(PRODL), s.cvt16()); mov(r11, s); shr(r11, 16); mov(W(PRODM), r11w);
        mov(r11, s); shr(r11, 32); movzx(r11d, r11b); mov(W(PRODH), r11w); mov(W(PRODM2), 0);
    }
    void roundTo16(const Reg64& d) { // the DSP's rounding of the low word (round half to even at bit 16)
        mov(r11, d); shr(r11, 16); and_(r11d, 1); add(d, r11); add(d, 0x7FFF); and_(d, -65536);
    }
    void prodRound(const Reg64& d) { loadProd(d); roundTo16(d); }
    // d = product of two registers in the mode SR selects. sign: 0 signed, 1 both unsigned when SU, 2 first unsigned when SU.
    void emitMul(const Reg64& d, uint32_t regA, uint32_t regB, int sign) {
        movsx(d, W(regA)); movsx(r10, W(regB)); movzx(r11d, W(SR));
        if (sign) {
            Label skip;
            test(r11d, 0x8000); jz(skip);
            movzx(d.cvt32(), W(regA));
            if (sign == 1) movzx(r10d, W(regB));
            L(skip);
        }
        imul(d, r10);
        Label noDouble;
        test(r11d, 0x2000); jnz(noDouble);
        add(d, d);
        L(noDouble);
    }

    // ---- flags ----
    void flags64(const Reg64& v, const Reg32* carry = nullptr, const Reg32* ovf = nullptr) { // v: sign-extended 40-bit result
        movzx(r10d, W(SR)); and_(r10d, 0xFFC0);
        if (carry) or_(r10d, *carry);
        if (ovf) { mov(r11d, *ovf); shl(r11d, 1); or_(r10d, r11d); shl(r11d, 6); or_(r10d, r11d); }
        test(v, v); setz(r11b); movzx(r11d, r11b); shl(r11d, 2); or_(r10d, r11d);
        mov(r11, v); shr(r11, 63); shl(r11d, 3); or_(r10d, r11d);
        movsxd(r11, v.cvt32()); cmp(r11, v); setne(r11b); movzx(r11d, r11b); shl(r11d, 4); or_(r10d, r11d);
        mov(r11d, v.cvt32()); add(r11d, r11d); xor_(r11d, v.cvt32()); not_(r11d); shr(r11d, 31); shl(r11d, 5); or_(r10d, r11d);
        mov(W(SR), r10w);
    }
    void flags16(const Reg32& v, const Reg32* above = nullptr) { // v: zero-extended 16-bit result
        movzx(r10d, W(SR)); and_(r10d, 0xFFC0);
        test(v, v); setz(r11b); movzx(r11d, r11b); shl(r11d, 2); or_(r10d, r11d);
        mov(r11d, v); shr(r11d, 15); and_(r11d, 1); shl(r11d, 3); or_(r10d, r11d);
        if (above) { mov(r11d, *above); shl(r11d, 4); or_(r10d, r11d); }
        mov(r11d, v); add(r11d, r11d); xor_(r11d, v); not_(r11d); shr(r11d, 15); and_(r11d, 1); shl(r11d, 5); or_(r10d, r11d);
        mov(W(SR), r10w);
    }
    void stickyOverflow(const Reg64& t) { // t bit 39 = overflow; only the sticky bit when the other flags are dead
        Label skip;
        bt(t, 39); jnc(skip);
        or_(W(SR), 0x80);
        L(skip);
    }
    // acc[d] += rcx (sub: -=), flags as the interpreter computes them. keep=false: compare only.
    void addSub(uint32_t d, bool sub_, bool keep, bool live) {
        loadAcc(rax, d);
        mov(rdx, rax);
        if (sub_) sub(rdx, rcx); else add(rdx, rcx);
        if (keep) storeAcc(d, rdx);
        sext40(rdx);
        mov(r8, rcx);
        if (sub_) neg(r8);
        mov(rdi, rax); xor_(rdi, rdx); xor_(r8, rdx); and_(rdi, r8);
        if (live) {
            cmp(rax, rdx);
            if (sub_) setae(sil); else seta(sil);
            movzx(esi, sil);
            shr(rdi, 39); and_(edi, 1);
            flags64(rdx, &esi, &edi);
        } else stickyOverflow(rdi);
    }
    void setAccFlags(uint32_t d, const Reg64& v, bool live) { storeAcc(d, v); if (live) { sext40(v); flags64(v); } }

    // ---- data memory ----
    // ecx = address (16 bits); result in eax
    void dread() {
        Label fast, done;
        mov(r11d, ecx); shr(r11d, 8); cmp(r11d, 0xFF); jne(fast);
        mov(A1.cvt32(), ecx); mov(A0, rbx); callFn(reinterpret_cast<const void*>(&H_HwRead));
        jmp(done);
        L(fast);
        movzx(eax, word[r13 + rcx * 2]);
        L(done);
    }
    // ecx = address, edx = value
    void dwrite() {
        Label fast, done;
        mov(r11d, ecx); shr(r11d, 8); cmp(r11d, 0xFF); jne(fast);
        mov(r10d, ecx); mov(r11d, edx);
        mov(A0, rbx); mov(A1.cvt32(), r10d); mov(A2.cvt32(), r11d);
        callFn(reinterpret_cast<const void*>(&H_HwWrite));
        jmp(done);
        L(fast);
        mov(word[r13 + rcx * 2], dx);
        L(done);
    }
    // eax = register value as a store sees it (the middle word of an accumulator saturates in 40-bit mode)
    void readRegSat(uint32_t reg) {
        movzx(eax, W(reg));
        if (reg != ACM0 && reg != ACM1) return;
        Label plain, fits;
        movzx(esi, W(SR)); bt(esi, 14); jnc(plain);
        loadAcc(rcx, reg - ACM0);
        movsxd(rdx, ecx); cmp(rdx, rcx); je(fits);
        mov(eax, 0x7FFF); mov(esi, 0x8000); test(rcx, rcx); cmovle(eax, esi);
        L(fits);
        L(plain);
    }
    void extendAcc(uint32_t reg, const Reg32& v) { // after loading the middle word in 40-bit mode
        if (reg != ACM0 && reg != ACM1) return;
        Label skip;
        movzx(r11d, W(SR)); bt(r11d, 14); jnc(skip);
        movsx(r11d, v.cvt16()); sar(r11d, 15); mov(W(ACH0 + (reg - ACM0)), r11w); mov(W(ACL0 + (reg - ACM0)), 0);
        L(skip);
    }
    void writeReg(uint32_t reg, const Reg32& v) { // not for the stack registers
        if (reg == ACH0 || reg == ACH0 + 1) { movsx(r11d, v.cvt8()); mov(W(reg), r11w); }
        else if (reg == CR || reg == PRODH) { movzx(r11d, v.cvt8()); mov(W(reg), r11w); }
        else mov(W(reg), v.cvt16());
        extendAcc(reg, v);
    }

    // ---- address registers ----
    void incAr(uint32_t a) {
        movzx(eax, W(a)); movzx(ecx, W(WR0 + a)); lea(edx, ptr[rax + 1]); mov(esi, edx); xor_(esi, eax);
        mov(edi, ecx); or_(edi, 1); shl(edi, 1); mov(r8d, edx); sub(r8d, ecx); sub(r8d, 1);
        cmp(esi, edi); cmova(edx, r8d); mov(W(a), dx);
    }
    void decAr(uint32_t a) { callConst(reinterpret_cast<const void*>(&H_DecAr), a); mov(W(a), ax); }
    void addAr(uint32_t a, uint32_t ixReg) { callConst(reinterpret_cast<const void*>(&H_AddAr), a, ixReg); mov(W(a), ax); }
    void subAr(uint32_t a, uint32_t ixReg) { callConst(reinterpret_cast<const void*>(&H_SubAr), a, ixReg); mov(W(a), ax); }
    void stepAr(uint32_t a, bool byIndex) { if (byIndex) addAr(a, IX0 + a); else incAr(a); }
    void arMode(uint32_t a, uint32_t mode) { if (mode == 1) decAr(a); else if (mode == 2) incAr(a); else if (mode == 3) addAr(a, IX0 + a); }

    // ---- extended opcodes ----
    struct Pending { uint32_t reg; Reg32 host; };
    Pending pend[2];
    int pendN = 0;
    void pendFrom0(uint32_t reg) { const Reg32 h = pendN == 0 ? r15d : ebp; mov(h, eax); pend[pendN++] = { reg, h }; }
    void extPre(uint32_t ext) {
        pendN = 0;
        if (ext >= 0xC0u) {
            const uint32_t s = ext & 3u;
            uint32_t sreg, reg0, reg1;
            if (s == 3) { sreg = (ext >> 5) & 1u; const uint32_t rreg = (ext >> 4) & 1u; reg0 = AXH0 + rreg; reg1 = AXL0 + rreg; }
            else { sreg = s; reg0 = AXL0 + ((ext >> 5) & 1u) * 2u; reg1 = AXL1 + ((ext >> 4) & 1u) * 2u; }
            movzx(ecx, W(sreg)); dread(); pendFrom0(reg0);
            movzx(ecx, W(3)); dread(); pendFrom0(reg1);
            stepAr(sreg, ext & 4u); stepAr(3, ext & 8u);
        } else if (ext >= 0x80u) {
            const uint32_t dreg = AXL0 + ((ext >> 4) & 3u), acm = ACM0 + (ext & 1u);
            const uint32_t storeAr = (ext & 2u) ? 0u : 3u, loadAr = (ext & 2u) ? 3u : 0u;
            readRegSat(acm); mov(edx, eax); movzx(ecx, W(storeAr)); dwrite();
            movzx(ecx, W(loadAr)); dread(); pendFrom0(dreg);
            stepAr(0, ext & 4u); stepAr(3, ext & 8u);
        } else if (ext >= 0x40u) {
            const uint32_t dreg = AXL0 + ((ext >> 3) & 7u), s = ext & 3u;
            movzx(ecx, W(s)); dread(); pendFrom0(dreg);
            stepAr(s, ext & 4u);
        } else if (ext >= 0x20u) {
            const uint32_t sreg = ACL0 + ((ext >> 3) & 3u), d = ext & 3u;
            readRegSat(sreg); mov(edx, eax); movzx(ecx, W(d)); dwrite();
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
        for (int i = 0; i < pendN; i++) { mov(W(pend[i].reg), pend[i].host.cvt16()); extendAcc(pend[i].reg, pend[i].host); }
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

    // eax = new middle word of acc r; the flags of a logic operation
    void logicResult(uint32_t r, bool live) {
        mov(W(ACM0 + r), ax);
        if (!live) return;
        mov(r9d, eax);
        loadAcc(rcx, r); movsxd(rdx, ecx); cmp(rdx, rcx); setne(r8b); movzx(r8d, r8b);
        flags16(r9d, &r8d);
    }

    // ---- one native instruction ----
    void emitNative(const Insn& in) {
        const uint16_t op = in.op;
        const uint32_t hi = op >> 12;
        const bool live = in.flagsLive;
        if (hi >= 3) {
            const uint32_t d = (op >> 8) & 1u;
            extPre(hi == 3 ? (op & 0x7Fu) : (op & 0xFFu));
            auto operand = [&](uint32_t sel) { // rcx = second operand of the add/sub/move rows
                if (sel < 4) { movsx(rcx, W(AXL0 + sel)); shl(rcx, 16); }
                else if (sel < 6) loadAx(rcx, sel - 4);
                else if (sel == 6) loadAcc(rcx, 1 - d);
                else loadProd(rcx);
            };
            auto mulRow = [&](uint32_t r, uint32_t low) { // r9 = new product; finish the ..MVZ/..AC/..MV forms
                switch (low >> 1) {
                case 1: prodRound(rdx); storeProd(r9); setAccFlags(r, rdx, live); break;
                case 2: loadAcc(rdx, r); loadProd(rsi); add(rdx, rsi); storeProd(r9); setAccFlags(r, rdx, live); break;
                case 3: loadProd(rdx); storeProd(r9); setAccFlags(r, rdx, live); break;
                default: storeProd(r9); break;
                }
            };
            auto mulSel = [&](uint32_t s, uint32_t t) {
                const uint32_t a = s ? AXH0 : AXL0, b = t ? AXH1 : AXL1;
                if (!s && !t) emitMul(r9, a, b, 1);
                else if (!s && t) emitMul(r9, a, b, 2);
                else if (s && !t) emitMul(r9, b, a, 2);
                else emitMul(r9, a, b, 0);
            };
            switch (hi) {
            case 0x3:
                movzx(eax, W(ACM0 + d));
                if (!(op & 0x80u)) {
                    const uint32_t s = (op >> 9) & 1u;
                    switch ((op >> 10) & 3u) {
                    case 0: movzx(ecx, W(AXH0 + s)); xor_(eax, ecx); break;
                    case 1: movzx(ecx, W(AXH0 + s)); and_(eax, ecx); break;
                    case 2: movzx(ecx, W(AXH0 + s)); or_(eax, ecx); break;
                    default: movzx(ecx, W(ACM0 + (1 - d))); if (op & 0x200u) or_(eax, ecx); else and_(eax, ecx); break;
                    }
                } else {
                    if (((op >> 9) & 7u) == 0) { movzx(ecx, W(ACM0 + (1 - d))); xor_(eax, ecx); }
                    else { not_(eax); and_(eax, 0xFFFF); }
                }
                logicResult(d, live);
                break;
            case 0x4: case 0x5:
                operand((op >> 9) & 7u);
                addSub(d, hi == 5, true, live);
                break;
            case 0x6:
                operand((op >> 9) & 7u);
                setAccFlags(d, rcx, live);
                break;
            case 0x7:
                switch ((op >> 9) & 7u) {
                case 0: case 1: movzx(ecx, W(AXL0 + ((op >> 9) & 1u))); addSub(d, false, true, live); break;
                case 2: mov(ecx, 0x10000); addSub(d, false, true, live); break;
                case 3: mov(ecx, 1); addSub(d, false, true, live); break;
                case 4: mov(ecx, 0x10000); addSub(d, true, true, live); break;
                case 5: mov(ecx, 1); addSub(d, true, true, live); break;
                case 6: loadAcc(rcx, d); neg(rcx); setAccFlags(d, rcx, live); break;
                default: loadProd(rcx); neg(rcx); setAccFlags(d, rcx, live); break;
                }
                break;
            case 0x8: {
                const uint32_t sub_ = (op >> 8) & 15u;
                switch (sub_) {
                case 0x1: case 0x9: xor_(ecx, ecx); setAccFlags((op >> 11) & 1u, rcx, live); break;
                case 0x2: loadAcc(rcx, 1); addSub(0, true, false, live); break;
                case 0x4: xor_(ecx, ecx); storeProd(rcx); break;
                case 0x5: if (live) { loadProd(rcx); flags64(rcx); } break;
                case 0x6: case 0x7: if (live) { movzx(r9d, W(AXH0 + (sub_ & 1u))); flags16(r9d); } break;
                case 0xA: case 0xB: case 0xC: case 0xD: case 0xE: case 0xF: {
                    const uint32_t bit = (sub_ <= 0xB) ? 0x2000u : (sub_ <= 0xD) ? 0x8000u : 0x4000u;
                    if (sub_ & 1u) or_(W(SR), int(bit)); else and_(W(SR), int(~bit & 0xFFFFu));
                    break;
                }
                default: break;
                }
                break;
            }
            case 0x9: case 0xA: case 0xB: case 0xC: case 0xD: {
                const uint32_t low = (op >> 8) & 7u, sbit = (op >> 11) & 1u;
                if (low == 1) {
                    if (hi == 0x9) { loadAcc(rcx, sbit); sar(rcx, 16); setAccFlags(sbit, rcx, live); }
                    else if (hi == 0xA) { loadAcc(rcx, sbit); mov(rdx, rcx); neg(rdx); test(rcx, rcx); cmovl(rcx, rdx); setAccFlags(sbit, rcx, live); }
                    else if (hi == 0xB) { if (live) { loadAcc(rcx, sbit); flags64(rcx); } }
                    else { movsx(rcx, W(AXH0 + ((op >> 12) & 1u))); shl(rcx, 16); addSub(sbit, true, false, live); }
                    break;
                }
                if (hi == 0x9) emitMul(r9, AXL0 + sbit, AXH0 + sbit, 0);
                else if (hi == 0xA || hi == 0xB) mulSel((op >> 12) & 1u, (op >> 11) & 1u);
                else emitMul(r9, ACM0 + ((op >> 12) & 1u), AXH0 + ((op >> 11) & 1u), 0);
                mulRow(d, low);
                break;
            }
            case 0xE: {
                const uint32_t s = (op >> 9) & 1u, t = (op >> 8) & 1u;
                if (op & 0x0800u) emitMul(r9, ACM0 + s, AXH0 + t, 0);
                else emitMul(r9, s ? AXH0 : AXL0, t ? AXH1 : AXL1, 0);
                loadProd(rdx);
                if (op & 0x0400u) sub(rdx, r9); else add(rdx, r9);
                storeProd(rdx);
                break;
            }
            default:
                switch ((op >> 9) & 7u) {
                case 0: loadAcc(rcx, d); shl(rcx, 16); setAccFlags(d, rcx, live); break;
                case 1: case 3:
                    emitMul(r9, AXL0 + d, AXH0 + d, 0); loadProd(rdx);
                    if (((op >> 9) & 7u) == 3) sub(rdx, r9); else add(rdx, r9);
                    storeProd(rdx);
                    break;
                case 2: loadAcc(rcx, d); shr(rcx, 16); and_(ecx, 0xFFFFFF); setAccFlags(d, rcx, live); break;
                case 4: case 5: {
                    prodRound(rax);
                    loadAx(rcx, (op >> 9) & 1u); and_(rcx, -65536);
                    mov(rdx, rax); add(rdx, rcx); storeAcc(d, rdx);
                    if (live) { sext40(rdx); cmp(rax, rdx); seta(sil); movzx(esi, sil); flags64(rdx, &esi); }
                    break;
                }
                case 6: loadAcc(rcx, d); roundTo16(rcx); setAccFlags(d, rcx, live); break;
                default: prodRound(rcx); setAccFlags(d, rcx, live); break;
                }
                break;
            }
            extPost();
            return;
        }
        if (hi == 2) { // LRS / SRS
            const uint32_t reg = AXL0 + ((op >> 8) & 7u);
            auto address = [&] { movzx(ecx, W(CR)); shl(ecx, 8); or_(ecx, int(op & 0xFFu)); and_(ecx, 0xFFFF); };
            if (op & 0x0800u) { readRegSat(reg); mov(edx, eax); address(); dwrite(); }
            else { address(); dread(); writeReg(reg, eax); }
            return;
        }
        if (hi == 1) {
            const uint32_t sub_ = (op >> 8) & 15u;
            switch (sub_) {
            case 0x2: case 0x3: {
                const uint32_t bit = 1u << (6u + (op & 7u));
                if (sub_ == 3) or_(W(SR), int(bit)); else and_(W(SR), int(~bit & 0xFFFFu));
                break;
            }
            case 0x4: case 0x5: {
                const uint32_t r = (op >> 8) & 1u, kind = (op >> 6) & 3u, imm = op & 0x3Fu;
                loadAcc(rcx, r);
                if (kind == 0 || kind == 2) { if (imm) shl(rcx, int(imm)); }
                else {
                    const uint32_t sh = imm ? 0x40u - imm : 0u;
                    if (kind == 1) { shl(rcx, 24); shr(rcx, 24); if (sh) shr(rcx, int(sh)); }
                    else if (sh) sar(rcx, int(sh));
                }
                setAccFlags(r, rcx, live);
                break;
            }
            case 0x6: // SI
                mov(ecx, uint32_t(uint16_t(int16_t(int8_t(op & 0xFFu))))); mov(edx, uint32_t(in.imm));
                dwrite();
                break;
            case 0x8: case 0x9: { // LRR family
                const uint32_t s = (op >> 5) & 3u, dreg = op & 31u, mode = (op >> 7) & 3u;
                movzx(ecx, W(s)); dread();
                writeReg(dreg, eax);
                arMode(s, mode);
                break;
            }
            case 0xA: case 0xB: { // SRR family
                const uint32_t dreg = (op >> 5) & 3u, s = op & 31u, mode = (op >> 7) & 3u;
                readRegSat(s); mov(edx, eax);
                movzx(ecx, W(dreg)); dwrite();
                arMode(dreg, mode);
                break;
            }
            default: { // MRR
                const uint32_t dreg = (op >> 5) & 31u, s = op & 31u;
                readRegSat(s);
                writeReg(dreg, eax);
                break;
            }
            }
            return;
        }
        if (op < 0x0200u) {
            const uint32_t reg = op & 31u;
            if ((op & 0xFFE0u) == 0x0080u) { mov(eax, uint32_t(in.imm)); writeReg(reg, eax); }
            else if ((op & 0xFFE0u) == 0x00C0u) { mov(ecx, uint32_t(in.imm)); dread(); writeReg(reg, eax); }
            else if ((op & 0xFFE0u) == 0x00E0u) { readRegSat(reg); mov(edx, eax); mov(ecx, uint32_t(in.imm)); dwrite(); }
            else if ((op & 0xFFFCu) == 0x0004u) decAr(op & 3u);
            else if ((op & 0xFFFCu) == 0x0008u) incAr(op & 3u);
            else if ((op & 0xFFFCu) == 0x000Cu) subAr(op & 3u, IX0 + (op & 3u));
            else if ((op & 0xFFF0u) == 0x0010u) addAr(op & 3u, IX0 + ((op >> 2) & 3u));
            return; // everything else in this range does nothing
        }
        if (op < 0x0400u) {
            const uint32_t r = (op >> 8) & 1u, sub_ = (op >> 4) & 15u;
            auto setLzIfZero = [&] { // after a compare: SR bit 6 = ZF
                setz(r11b); movzx(r11d, r11b); shl(r11d, 6);
                movzx(eax, W(SR)); and_(eax, 0xFFBF); or_(eax, r11d); mov(W(SR), ax);
            };
            const int64_t immHi = int64_t(int16_t(in.imm)) << 16;
            switch (sub_) {
            case 0x0: mov(rcx, immHi); addSub(r, false, true, live); break;
            case 0x2: movzx(eax, W(ACM0 + r)); xor_(eax, int(in.imm)); logicResult(r, live); break;
            case 0x4: movzx(eax, W(ACM0 + r)); and_(eax, int(in.imm)); logicResult(r, live); break;
            case 0x6: movzx(eax, W(ACM0 + r)); or_(eax, int(in.imm)); logicResult(r, live); break;
            case 0x8: mov(rcx, immHi); addSub(r, true, false, live); break;
            case 0xA: movzx(edx, W(ACM0 + r)); and_(edx, int(in.imm)); test(edx, edx); setLzIfZero(); break;
            default:  movzx(edx, W(ACM0 + r)); and_(edx, int(in.imm)); cmp(edx, int(in.imm)); setLzIfZero(); break; // ANDCF
            }
            return;
        }
        if (op < 0x0800u) { // ADDIS / CMPIS
            const uint32_t r = (op >> 8) & 1u;
            mov(rcx, int64_t(int8_t(op & 0xFFu)) << 16);
            if (op < 0x0600u) addSub(r, false, true, live); else addSub(r, true, false, live);
            return;
        }
        // LRIS
        mov(eax, uint32_t(uint16_t(int16_t(int8_t(op & 0xFFu)))));
        writeReg(AXL0 + ((op >> 8) & 7u), eax);
    }

    // ---- block exits ----
    void exitTo(uint32_t count) { if (count) sub(r14, int(count)); jmp(exitStub, T_NEAR); }
    void exitConst(uint16_t pc, uint32_t count) { mov(word[rbx + offPc], pc); exitTo(count); }
    // The loop stack is checked after the instruction whose last word is at `last`.
    void loopCheck(uint16_t last, uint16_t next, uint16_t head, Label& headCode, uint32_t count, bool backEdge) {
        if (last == 0) { exitConst(next, count); return; }
        Label noLoop, loopDone;
        movzx(eax, byte[rbx + offSp + 2]); movzx(edx, word[rbx + rax * 2 + offStack + 2 * 64]);
        cmp(edx, int(last)); jne(noLoop, T_NEAR);
        movzx(edi, byte[rbx + offSp + 3]); movzx(r9d, word[rbx + rdi * 2 + offStack + 3 * 64]);
        test(r9d, r9d); jz(noLoop, T_NEAR);
        sub(r9d, 1); mov(word[rbx + rdi * 2 + offStack + 3 * 64], r9w);
        test(r9d, r9d); jz(loopDone, T_NEAR);
        movzx(r10d, byte[rbx + offSp + 0]); movzx(r11d, word[rbx + r10 * 2 + offStack]);
        mov(word[rbx + offPc], r11w);
        if (backEdge) {
            Label other;
            cmp(r11d, int(head)); jne(other);
            sub(r14, int(count));
            jg(headCode, T_NEAR);
            jmp(exitStub, T_NEAR);
            L(other);
        }
        exitTo(count);
        L(loopDone);
        for (int k : { 0, 2, 3 }) { mov(al, byte[rbx + offSp + k]); sub(al, 1); and_(al, 31); mov(byte[rbx + offSp + k], al); }
        L(noLoop);
        exitConst(next, count);
    }

    // ---- compile ----
    const uint8_t* Compile(uint16_t start) {
        if (kCodeSize - getSize() < 16384) return nullptr; // caller flushes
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
        align(16);
        const uint8_t* head = getCurr();
        Label headCode;
        L(headCode);
        const uint32_t count = uint32_t(ins.size());
        for (const Insn& in : ins) {
            if (in.kind == kNative) emitNative(in);
            else callConst(reinterpret_cast<const void*>(&H_Interp), in.pc);
        }
        const Insn& lastIn = ins.back();
        if (endsControl || lastIn.kind != kNative) exitTo(count); // the interpreter set pc and did the loop check
        else if (endsLoop) loopCheck(uint16_t(pc - 1), pc, start, headCode, count, !verify);
        else exitConst(pc, count);
        table[start] = head;
        blockLen[start] = uint8_t(count);
        verifyLeft[start] = 200;
        blocks++;
        return head;
    }

    void Flush() {
        std::fill(table.begin(), table.end(), nullptr);
        std::fill(loopEnd.begin(), loopEnd.end(), 0);
        setSize(codeStart);
        // Loop ends are pushed by BLOOP/BLOOPI (their operand) and LOOP/LOOPI (the next instruction). Every
        // word is treated as a possible instruction: a wrong guess only costs an extra check.
        const uint32_t n = uint32_t(c.iram_.size());
        for (uint32_t a = 0; a < n; a++) {
            const uint16_t op = c.iram_[a];
            if ((op & 0xFFE0u) == 0x0060u || (op & 0xFF00u) == 0x1100u) loopEnd[c.Code(uint16_t(a + 1))] = 1;
            if ((op & 0xFFE0u) == 0x0040u || (op & 0xFF00u) == 0x1000u) loopEnd[uint16_t(a + 1)] = 1;
        }
    }

    void EmitTrampolines() {
        // int64_t enter(DspCore*, uint16_t* dram, int64_t budget, const void* code)
        enter = getCurr<int64_t (*)(DspCore*, uint16_t*, int64_t, const void*)>();
        push(rbx); push(rbp); push(r12); push(r13); push(r14); push(r15); push(rsi); push(rdi);
        sub(rsp, 40); // 16-byte aligned at calls, with the 32 bytes Windows' convention reserves
        mov(rbx, A0); mov(r13, A1); mov(r14, A2);
        lea(r12, ptr[rbx + offR]);
        jmp(A3);
        align(16);
        exitStub = getCurr();
        mov(rax, r14);
        add(rsp, 40);
        pop(rdi); pop(rsi); pop(r15); pop(r14); pop(r13); pop(r12); pop(rbp); pop(rbx);
        ret();
        align(64);
        codeStart = getSize();
    }

    // Runs the block in the interpreter and in compiled code from the same state and compares.
    void VerifyRun(uint16_t pc, const uint8_t* fn) {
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
        enter(&c, c.dram_.data(), 1 << 20, fn);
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
            const uint8_t* fn = table[pc];
            if (!fn) {
                fn = Compile(pc);
                if (!fn) { Flush(); fn = Compile(pc); }
            }
            if (verify && verifyLeft[pc]) { VerifyRun(pc, fn); budget -= blockLen[pc]; }
            else budget = enter(&c, c.dram_.data(), budget, fn);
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
    if (debug::Value("jit.off") || debug::Value("jit.dsp.off")) return false;
    void* mem = AllocCode();
    if (!mem) return false;
    try {
        jit_ = new DspJit(*this, mem);
        DspJit& j = *jit_;
        j.verify = debug::Value("jit.dsp.verify") != nullptr;
        j.stats = debug::Value("jit.stats") != nullptr;
        const uint8_t* self = reinterpret_cast<const uint8_t*>(this);
        j.offPc = int32_t(reinterpret_cast<const uint8_t*>(&pc_) - self);
        j.offSp = int32_t(reinterpret_cast<const uint8_t*>(&sp_[0]) - self);
        j.offStack = int32_t(reinterpret_cast<const uint8_t*>(&stack_[0][0]) - self);
        j.offR = int32_t(reinterpret_cast<const uint8_t*>(&r_[0]) - self);
        j.EmitTrampolines();
        j.Flush();
    } catch (const std::exception& e) {
        std::printf("[JIT] audio DSP recompiler failed to start (%s); the DSP runs in its interpreter\n", e.what());
        delete jit_; jit_ = nullptr;
        return false;
    }
    std::printf("[JIT] audio DSP x86-64 recompiler ready%s\n", jit_->verify ? " (verifying every block against the interpreter)" : "");
    return true;
}
uint32_t DspCore::JitRun(int64_t budget) {
    try {
        return jit_->Run(budget);
    } catch (const std::exception& e) {
        // An emitter error is a bug in this file; say so and go on in the interpreter rather than lose the sound.
        std::printf("[JIT] audio DSP recompiler: %s; the DSP continues in its interpreter\n", e.what());
        std::fflush(stdout);
        jit_ = nullptr;
        return 0;
    }
}

} // namespace console
