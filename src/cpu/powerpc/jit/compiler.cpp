// The block compiler: one extended basic block of Espresso code to x86-64, emitted with Xbyak.
// Instruction for instruction it does what the arm64 compiler at the tag macos-final did; what each
// one computes is checked against the interpreter by the differential self test (--test-jit).
#include "debug/switches.h"
#include "cpu/powerpc/jit/state.h"
#include <xbyak/xbyak.h>
#include <deque>
#include <functional>

namespace espresso {
namespace jit {
namespace detail {

using namespace Xbyak;
using namespace Xbyak::util;

// The C calling convention's first four integer arguments.
#if defined(_WIN32)
static const Reg64 A0 = rcx, A1 = rdx, A2 = r8, A3 = r9;
#else
static const Reg64 A0 = rdi, A1 = rsi, A2 = rdx, A3 = rcx;
#endif
static constexpr int32_t kGprOff = int32_t(offsetof(EspressoCore, gpr));
// The entry trampoline's frame below its pushes: the 32 bytes Windows' convention reserves for a
// callee, and there also room for xmm6-xmm15, which that convention has the callee keep.
#if defined(_WIN32)
static constexpr uint32_t kFrame = 40 + 160;
#else
static constexpr uint32_t kFrame = 40;
#endif

// The register cache: host registers that hold guest registers within a block. Generated code calls
// nothing with them live (they are written back before a call and loaded again after it), so whether
// the C convention keeps them does not matter. GPRs in eight 32-bit registers, FPRs in ten xmm
// registers, a paired single's two lanes in one (ps0 low, ps1 high).
static const Reg32 kGprHost[] = {Reg32(Operand::ESI), Reg32(Operand::EDI), Reg32(8), Reg32(9), Reg32(10), Reg32(11)};
static const Xmm kFprHost[] = {Xmm(6), Xmm(7), Xmm(8), Xmm(9), Xmm(10), Xmm(11), Xmm(12), Xmm(13), Xmm(14), Xmm(15)};
static constexpr int kGprSlots = int(sizeof(kGprHost) / sizeof(kGprHost[0]));
static constexpr int kFprSlots = int(sizeof(kFprHost) / sizeof(kFprHost[0]));

// rbx + this = the field (guest registers and the core's other fields).
static inline int32_t Gpr(uint32_t r) { return int32_t(r * 4u); }
static inline int32_t F0(uint32_t r) { return GOFF(fpr) + int32_t(r * 8u); }
static inline int32_t F1(uint32_t r) { return GOFF(ps1) + int32_t(r * 8u); }
static constexpr int32_t kCr = GOFF(cr), kXer = GOFF(xer), kLr = GOFF(lr), kCtr = GOFF(ctr); // (words 32-35 of the cache)

// eax = guest pc: jump to its block when this core's lookup table has it, else to `miss`.
static void EmitLookup(CodeGenerator& g, const void* miss) {
    g.mov(g.ecx, g.eax);
    g.shr(g.ecx, 28);
    g.mov(g.edx, g.dword[g.rbx + g.rcx * 4 + GOFF(jitSegKey)]);
    g.mov(g.ecx, g.eax);
    g.shr(g.ecx, 2);
    g.and_(g.ecx, (1u << kFastBits) - 1u);
    g.shl(g.ecx, 4);
    g.cmp(g.eax, g.dword[g.r13 + g.rcx]);
    g.jne(miss);
    g.cmp(g.edx, g.dword[g.r13 + g.rcx + 4]);
    g.jne(miss);
    g.jmp(g.ptr[g.r13 + g.rcx + 8]); // (an indirect jump takes a sizeless operand)
}

void EmitTrampolines() {
    CodeGenerator g(4096, S->base);
    // int32_t enter(void* gprBase, void* fn, int32_t budgetMinus1)
    S->enter = reinterpret_cast<int32_t (*)(void*, void*, int32_t)>(const_cast<uint8_t*>(g.getCurr()));
    g.push(g.rbx); g.push(g.rbp); g.push(g.r12); g.push(g.r13);
    g.push(g.r14); g.push(g.r15); g.push(g.rsi); g.push(g.rdi);
    g.sub(g.rsp, kFrame); // 16-byte aligned at calls, with the 32 bytes Windows' convention reserves
#if defined(_WIN32)
    for (int i = 0; i < 10; i++) g.movaps(g.xword[g.rsp + 32 + i * 16], Xmm(6 + i)); // callee-saved there
#endif
    g.mov(g.rbx, A0);
    g.mov(g.ebp, A2.cvt32());
    g.mov(g.r12, g.qword[g.rbx + GOFF(jitTlb)]);
    g.mov(g.r13, g.qword[g.rbx + GOFF(jitFastMap)]);
    g.mov(g.r14, g.qword[g.rbx + GOFF(reserveMaskPtr)]);
    g.jmp(A1);
    g.align(16);
    S->exit = const_cast<uint8_t*>(g.getCurr());
    g.mov(g.eax, g.ebp);
#if defined(_WIN32)
    for (int i = 0; i < 10; i++) g.movaps(Xmm(6 + i), g.xword[g.rsp + 32 + i * 16]);
#endif
    g.add(g.rsp, kFrame);
    g.pop(g.rdi); g.pop(g.rsi); g.pop(g.r15); g.pop(g.r14);
    g.pop(g.r13); g.pop(g.r12); g.pop(g.rbp); g.pop(g.rbx);
    g.ret();
    g.align(16);
    S->exitStorePc = const_cast<uint8_t*>(g.getCurr());
    g.mov(g.dword[g.rbx + GOFF(pc)], g.eax);
    g.jmp(S->exit, CodeGenerator::T_NEAR);
    g.align(16);
    S->dispatch = const_cast<uint8_t*>(g.getCurr());
    g.mov(g.dword[g.rbx + GOFF(pc)], g.eax);
    EmitLookup(g, S->exit);
    g.align(64);
    S->codeStart = const_cast<uint8_t*>(g.getCurr());
    S->cur = S->codeStart;
}

// ---------------------------------------------------------------------------------------------
// Which guest registers an instruction reads and writes, for the register cache: which registers a
// block keeps in host registers, and which are loaded before each instruction. Only the instructions
// the block compiler emits inline need to be here; a wrong or missing entry costs speed, not
// correctness (a register not loaded is used from memory).
// ---------------------------------------------------------------------------------------------
RegUse Uses(uint32_t insn) {
    RegUse u;
    const uint32_t op = insn >> 26, d = (insn >> 21) & 31u, a = (insn >> 16) & 31u, b = (insn >> 11) & 31u, c = (insn >> 6) & 31u;
    const uint64_t D = 1ull << d, A = 1ull << a, B = 1ull << b, A0 = a ? A : 0u;
    const uint32_t FD = 1u << d, FA = 1u << a, FB = 1u << b, FC = 1u << c;
    const uint64_t CR = 1ull << kWordCr, XER = 1ull << kWordXer, LR = 1ull << kWordLr, CTR = 1ull << kWordCtr;
    const bool rc = (insn & 1u) != 0;
    auto record = [&] { u.gr |= CR | XER; u.gw |= CR; };      // CR0 from the result, SO from XER
    auto carry = [&] { u.gr |= XER; u.gw |= XER; };          // XER.CA (the other bits kept)
    auto branch = [&](uint32_t bo, bool lk) {
        if (!(bo & 4u)) { u.gr |= CTR; u.gw |= CTR; }
        if (!(bo & 0x10u)) u.gr |= CR;
        if (lk) u.gw |= LR;
    };
    switch (op) {
    case 7: u.gr = A; u.gw = D; break;
    case 8: case 12: u.gr = A; u.gw = D; carry(); break;
    case 13: u.gr = A; u.gw = D; carry(); record(); break;
    case 10: case 11: u.gr = A | CR | XER; u.gw = CR; break;
    case 14: case 15: u.gr = A0; u.gw = D; break;
    case 16: branch(d, rc); break;
    case 18: if (rc) u.gw = LR; break;
    case 19: {
        const uint32_t xo = (insn >> 1) & 1023u;
        if (xo == 16) { branch(d, rc); u.gr |= LR; }
        else if (xo == 528) { branch(d | 4u, rc); u.gr |= CTR; }
        else if (xo == 0 || xo == 33 || xo == 129 || xo == 193 || xo == 225 || xo == 257 || xo == 289 || xo == 417 || xo == 449) { u.gr = CR; u.gw = CR; }
        else if (xo != 150 && xo != 50) u.known = false;
        break;
    }
    case 20: u.gr = D | A; u.gw = A; if (rc) record(); break;
    case 21: u.gr = D; u.gw = A; if (rc) record(); break;
    case 23: u.gr = D | B; u.gw = A; if (rc) record(); break;
    case 24: case 25: case 26: case 27: u.gr = D; u.gw = A; break;
    case 28: case 29: u.gr = D; u.gw = A; record(); break;
    case 32: case 34: case 40: case 42: u.gr = A0; u.gw = D; break;
    case 33: case 35: case 41: case 43: u.gr = A0; u.gw = D | A; break;
    case 36: case 38: case 44: u.gr = D | A0; break;
    case 37: case 39: case 45: u.gr = D | A0; u.gw = A; break;
    case 46: u.gr = A0; u.gw = 0xFFFFFFFFull & (~0ull << d); break;
    case 47: u.gr = A0 | (0xFFFFFFFFull & (~0ull << d)); break;
    case 48: case 49: u.gr = A0; u.ff = FD; if (op & 1u) u.gw = A; break;          // lfs(u)
    case 50: case 51: u.gr = A0; u.fp = FD; if (op & 1u) u.gw = A; break;         // lfd(u): ps0 only
    case 52: case 53: case 54: case 55: u.gr = A0; u.fr = FD; if (op & 1u) u.gw = A; break;
    case 56: case 57: u.gr = A0; u.ff = FD; if (op & 1u) u.gw = A; break;          // psq_l(u)
    case 60: case 61: u.gr = A0; u.fr = FD; if (op & 1u) u.gw = A; break;          // psq_st(u)
    case 59: {
        const uint32_t xo = (insn >> 1) & 31u;
        u.ff = FD;
        u.fr = xo == 24 ? FB : (FA | (xo == 25 ? 0u : FB) | ((xo == 25 || xo >= 28) ? FC : 0u));
        break;
    }
    case 63: {
        const uint32_t xo5 = (insn >> 1) & 31u, xo10 = (insn >> 1) & 1023u;
        if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 25 || xo5 >= 28) { u.fp = FD; u.fr = FA | (xo5 == 25 ? 0u : FB) | ((xo5 == 25 || xo5 >= 28) ? FC : 0u); }
        else if (xo5 == 23) { u.fp = FD; u.fr = FA | FB | FC; }
        else if (xo5 == 26) { u.fp = FD; u.fr = FB; }
        else if (xo10 == 0 || xo10 == 32) { u.fr = FA | FB; u.gr = CR; u.gw = CR; }
        else if (xo10 == 12 || xo10 == 15 || xo10 == 40 || xo10 == 72 || xo10 == 136 || xo10 == 264) { u.fp = FD; u.fr = FB; }
        else if (xo10 == 583) u.fp = FD;
        else if (xo10 == 711) u.fr = FB;
        break;
    }
    case 4: {
        const uint32_t xo5 = (insn >> 1) & 31u, xo10 = (insn >> 1) & 1023u;
        if (xo10 == 1014) { u.gr = A0 | B; break; }                                  // dcbz_l
        if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 25 || xo5 >= 28) { u.ff = FD; u.fr = FA | (xo5 == 25 ? 0u : FB) | ((xo5 == 25 || xo5 >= 28) ? FC : 0u); }
        else if (xo5 == 10 || xo5 == 11 || xo5 == 14 || xo5 == 15) { u.ff = FD; u.fr = FA | FB | FC; }
        else if (xo5 == 12 || xo5 == 13) { u.ff = FD; u.fr = FA | FC; }
        else if (xo10 == 40 || xo10 == 72 || xo10 == 136 || xo10 == 264) { u.ff = FD; u.fr = FB; }
        else if (xo10 == 528 || xo10 == 560 || xo10 == 592 || xo10 == 624) { u.ff = FD; u.fr = FA | FB; }
        break;
    }
    case 31: {
        const uint32_t xo = (insn >> 1) & 1023u;
        switch (xo & ~0x200u) {
        case 40: case 235: case 266: case 459: case 491: u.gr = A | B; u.gw = D; if (rc) record(); return u;
        case 104: u.gr = A; u.gw = D; if (rc) record(); return u;
        case 8: case 10: u.gr = A | B; u.gw = D; carry(); if (rc) record(); return u;
        case 136: case 138: u.gr = A | B; u.gw = D; carry(); if (rc) record(); return u;
        case 200: case 202: case 232: case 234: u.gr = A; u.gw = D; carry(); if (rc) record(); return u;
        default: break;
        }
        switch (xo) {
        case 11: case 75: u.gr = A | B; u.gw = D; if (rc) record(); break;
        case 0: case 32: u.gr = A | B | CR | XER; u.gw = CR; break;
        case 19: u.gr = CR; u.gw = D; break;
        case 144: u.gr = D | CR; u.gw = CR; break;
        case 83: case 371: u.gw = D; break;
        case 339: {
            const uint32_t spr = a | (b << 5);
            u.gw = D;
            u.gr = spr == 1 ? XER : spr == 8 ? LR : spr == 9 ? CTR : 0u;
            break;
        }
        case 467: {
            const uint32_t spr = a | (b << 5);
            u.gr = D;
            u.gw = spr == 1 ? XER : spr == 8 ? LR : spr == 9 ? CTR : 0u;
            break;
        }
        case 24: case 536: case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476: u.gr = D | B; u.gw = A; if (rc) record(); break;
        case 792: u.gr = D | B; u.gw = A; carry(); if (rc) record(); break;
        case 824: u.gr = D; u.gw = A; carry(); if (rc) record(); break;
        case 26: case 922: case 954: u.gr = D; u.gw = A; if (rc) record(); break;
        case 23: case 87: case 279: case 343: case 534: case 790: case 20: u.gr = A0 | B; u.gw = D; break;
        case 55: case 119: case 311: case 375: u.gr = A0 | B; u.gw = D | A; break;
        case 151: case 215: case 407: case 662: case 918: u.gr = D | A0 | B; break;
        case 150: u.gr = D | A0 | B | CR | XER; u.gw = CR; break;
        case 183: case 247: case 439: u.gr = D | A0 | B; u.gw = A; break;
        case 535: u.gr = A0 | B; u.ff = FD; break;
        case 567: u.gr = A0 | B; u.ff = FD; u.gw = A; break;
        case 599: u.gr = A0 | B; u.fp = FD; break;
        case 631: u.gr = A0 | B; u.fp = FD; u.gw = A; break;
        case 663: case 727: case 983: u.gr = A0 | B; u.fr = FD; break;
        case 695: case 759: u.gr = A0 | B; u.fr = FD; u.gw = A; break;
        case 1014: case 54: case 86: case 246: case 278: case 470: case 598: case 854: case 566: u.gr = A0 | B; break;
        default: u.known = false; break; // (lswi and stswi among them: a run of registers, in the interpreter)
        }
        break;
    }
    case 17: break;
    default: u.known = false; break;
    }
    return u;
}

// ---------------------------------------------------------------------------------------------
// Block compiler
// ---------------------------------------------------------------------------------------------
struct Compiler : CodeGenerator {
    const uint32_t pc0, n;
    const uint32_t* const insns;
    const bool fpOn;
    uint32_t idx = 0, curPc = 0;
    std::deque<Label> labels;                 // (a deque: labels stay where they are)
    std::deque<std::function<void()>> late;   // out-of-line code, emitted after the block's body
    std::vector<Label*> exits;                // per instruction: leave after it (budget given back)
    struct Link { uint8_t* field; uint32_t target; };
    std::vector<Link> links;

    Compiler(uint32_t pc, uint32_t count, const uint32_t* words, bool fp)
        : CodeGenerator(kBlockRoom, S->cur), pc0(pc), n(count), insns(words), fpOn(fp), exits(count, nullptr),
          loadedAfter(count) {
        for (uint32_t r = 0; r < 32; r++) {
            gMem.push_back(dword[rbx + Gpr(r)]);
            fMem0.push_back(qword[rbx + F0(r)]);
            fMem1.push_back(qword[rbx + F1(r)]);
        }
        for (int32_t off : {kCr, kXer, kLr, kCtr}) gMem.push_back(dword[rbx + off]);
        Allocate();
    }

    // ---- register cache ----
    // "Words" are the 32-bit guest registers: the GPRs, CR, XER, LR and CTR (kWordCr...). Each word
    // and FPR the block uses most (at least twice) gets a host register for the whole block. At compile time the compiler knows which of those hold the guest value now (`loaded`:
    // brought in before the instruction that reads it first, or set by a write) and which differ from
    // EspressoCore (`dirty`). The rules:
    //  - loads happen only at the start of an instruction (Prepare), never on a path inside one, so
    //    every path through an instruction leaves the same registers loaded;
    //  - a write to a register not loaded makes it loaded (the writes are unconditional);
    //  - dirty registers are written back on every way out of the block (links, the dispatcher) and
    //    before every call; after a call every loaded register is loaded again (calls change them,
    //    and helpers may have changed the guest registers in memory). An exception or a fallback
    //    that leaves the block after a call finds EspressoCore exact already.
    //  - an out-of-line path writes back what was dirty where it left the inline code, and loads
    //    again what is loaded where it comes back (loadedAfter: the end of its instruction).
    struct Cached { uint64_t g = 0; uint32_t f = 0; };
    int8_t gSlot[kWords], fSlot[32];
    Cached loaded, dirty;
    std::vector<Cached> loadedAfter;
    std::vector<Address> gMem, fMem0, fMem1;

    void Allocate() {
        uint32_t gUse[kWords]{}, fUse[32]{};
        for (uint32_t i = 0; i < n; i++) {
            const RegUse u = Uses(insns[i]);
            for (uint32_t r = 0; r < kWords; r++) gUse[r] += uint32_t((u.gr >> r) & 1u) + uint32_t((u.gw >> r) & 1u);
            for (uint32_t r = 0; r < 32 && fpOn; r++) fUse[r] += ((u.fr >> r) & 1u) + ((u.fp >> r) & 1u) + ((u.ff >> r) & 1u);
        }
        auto pick = [](const uint32_t* use, int8_t* slot, uint32_t count, int slots) {
            for (uint32_t r = 0; r < count; r++) slot[r] = -1;
            for (int k = 0; k < slots; k++) {
                int best = -1;
                for (uint32_t r = 0; r < count; r++) if (slot[r] < 0 && use[r] >= 2u && (best < 0 || use[r] > use[best])) best = int(r);
                if (best < 0) break;
                slot[best] = int8_t(k);
            }
        };
        pick(gUse, gSlot, kWords, S->regCache ? kGprSlots : 0);
        pick(fUse, fSlot, 32, S->regCache ? kFprSlots : 0);
    }
    const Reg32& GReg(uint32_t r) const { return kGprHost[gSlot[r]]; }
    const Xmm& FReg(uint32_t r) const { return kFprHost[fSlot[r]]; }
    bool GIn(uint32_t r) const { return (loaded.g >> r) & 1u; }
    static uint64_t Bit(uint32_t r) { return 1ull << r; }
    bool FIn(uint32_t r) const { return (loaded.f >> r) & 1u; }
    // Loads what the instruction reads (and the FPRs whose ps1 it keeps) into their host registers.
    void Prepare(uint32_t insn) {
        const RegUse u = Uses(insn);
        const uint64_t g = u.gr & ~loaded.g;
        const uint32_t f = (u.fr | u.fp) & ~loaded.f;
        for (uint32_t r = 0; r < kWords; r++) if (((g >> r) & 1u) && gSlot[r] >= 0) { mov(GReg(r), gMem[r]); loaded.g |= Bit(r); }
        for (uint32_t r = 0; r < 32; r++) if (((f >> r) & 1u) && fSlot[r] >= 0) { movsd(FReg(r), fMem0[r]); movhpd(FReg(r), fMem1[r]); loaded.f |= 1u << r; }
    }
    void WriteBack(Cached d) {
        for (uint32_t r = 0; r < kWords; r++) if ((d.g >> r) & 1u) mov(gMem[r], GReg(r));
        for (uint32_t r = 0; r < 32; r++) if ((d.f >> r) & 1u) { movsd(fMem0[r], FReg(r)); movhpd(fMem1[r], FReg(r)); }
    }
    void Reload(Cached l) {
        for (uint32_t r = 0; r < kWords; r++) if ((l.g >> r) & 1u) mov(GReg(r), gMem[r]);
        for (uint32_t r = 0; r < 32; r++) if ((l.f >> r) & 1u) { movsd(FReg(r), fMem0[r]); movhpd(FReg(r), fMem1[r]); }
    }
    void Flush() { WriteBack(dirty); }                       // before leaving the block
    void BeforeCall() { Seen(); WriteBack(dirty); dirty = Cached{}; } // an inline call
    // Every register made dirty anywhere in the block, to check joinDirty against.
    Cached everDirty;
    void Seen() { everDirty.g |= dirty.g; everDirty.f |= dirty.f; }
    void AfterCall() { Reload(loaded); }
    // An out-of-line path of the current instruction: what to write back before its call, and (once
    // the block is emitted) what to load again before going back.
    struct OutOfLine { Cached dirty; uint32_t idx; };
    OutOfLine Leave() const { return {dirty, idx}; }
    void LateBeforeCall(const OutOfLine& o) { WriteBack(o.dirty); }
    void LateAfterCall(const OutOfLine& o) { Reload(loadedAfter[o.idx]); }

    // GPR as an operand: its host register when loaded, else its place in EspressoCore.
    const Operand& G(uint32_t r) const { return GIn(r) ? static_cast<const Operand&>(GReg(r)) : static_cast<const Operand&>(gMem[r]); }
    // The same, to be changed in place (read-modify-write).
    const Operand& GW(uint32_t r) { if (GIn(r)) dirty.g |= Bit(r); return G(r); }
    void SetGpr(uint32_t r, const Reg32& v) {
        if (gSlot[r] < 0) { mov(gMem[r], v); return; }
        if (GReg(r).getIdx() != v.getIdx()) mov(GReg(r), v);
        loaded.g |= Bit(r); dirty.g |= Bit(r);
    }
    void SetGprImm(uint32_t r, uint32_t v) {
        if (gSlot[r] < 0) { mov(gMem[r], v); return; }
        mov(GReg(r), v);
        loaded.g |= Bit(r); dirty.g |= Bit(r);
    }
    // FPRs: ps0 as a scalar operand, ps0 or ps1 or both into an xmm register, and the writes.
    const Operand& F0op(uint32_t r) const { return FIn(r) ? static_cast<const Operand&>(FReg(r)) : static_cast<const Operand&>(fMem0[r]); }
    void LoadF0(const Xmm& x, uint32_t r) { if (FIn(r)) movapd(x, FReg(r)); else movsd(x, fMem0[r]); }
    void LoadF1(const Xmm& x, uint32_t r) { if (FIn(r)) pshufd(x, FReg(r), 0xEE); else movsd(x, fMem1[r]); }
    void LoadPair(const Xmm& x, uint32_t r) { if (FIn(r)) movapd(x, FReg(r)); else { movsd(x, fMem0[r]); movhpd(x, fMem1[r]); } }
    void GetF0Bits(const Reg64& v, uint32_t r) { if (FIn(r)) movq(v, FReg(r)); else mov(v, fMem0[r]); }
    void SetF0(uint32_t r, const Xmm& x) { // ps0 alone
        if (!FIn(r)) { movsd(fMem0[r], x); return; }
        movsd(FReg(r), x);
        dirty.f |= 1u << r;
    }
    void SetF0Bits(uint32_t r, const Reg64& v) {
        if (!FIn(r)) { mov(fMem0[r], v); return; }
        movq(xmm5, v);
        movsd(FReg(r), xmm5);
        dirty.f |= 1u << r;
    }
    void SetPair(uint32_t r, const Xmm& x) { // ps0 = low lane, ps1 = high lane
        if (fSlot[r] < 0) { movsd(fMem0[r], x); movhpd(fMem1[r], x); return; }
        movapd(FReg(r), x);
        loaded.f |= 1u << r; dirty.f |= 1u << r;
    }
    void SetBoth(uint32_t r, const Xmm& x) { // ps0 = ps1 = the low lane
        if (fSlot[r] < 0) { movsd(fMem0[r], x); movsd(fMem1[r], x); return; }
        movddup(FReg(r), x);
        loaded.f |= 1u << r; dirty.f |= 1u << r;
    }

    Label& NewLabel() { labels.emplace_back(); return labels.back(); }
    const uint8_t* Here() const { return getCurr(); }

    // The exit taken when instruction idx has ended the block's run early (exception, interpreter
    // fallback that changed the flow): the instructions after it are given back.
    Label& ExitAfter() {
        if (!exits[idx]) {
            Label& l = NewLabel();
            exits[idx] = &l;
            const uint32_t k = n - idx - 1u;
            late.push_back([this, &l, k] { L(l); if (k) add(ebp, k); jmp(S->exit, T_NEAR); });
        }
        return *exits[idx];
    }
    void Budget() { const uint32_t k = n - idx - 1u; if (k) add(ebp, k); }
    void CallFn(const void* fn) { mov(rax, reinterpret_cast<uintptr_t>(fn)); call(rax); }
    void CoreArg() { lea(A0, ptr[rbx - kGprOff]); }
    void FailCheck() { cmp(dword[rbx + GOFF(jitFail)], 0); jne(ExitAfter(), T_NEAR); }

    // ---- exits ----
    void DispatchInline() { EmitLookup(*this, S->exitStorePc); } // eax = pc
    void LinkExit(uint32_t target) {
        if ((target ^ pc0) >> 28) { mov(eax, target); DispatchInline(); return; } // another segment: its own key
        while ((reinterpret_cast<uintptr_t>(getCurr()) + 1u) & 3u) nop(); // the rel32 aligned, patched atomically
        db(0xE9);
        links.push_back({const_cast<uint8_t*>(getCurr()), target});
        dd(0);
    }

    // ---- condition register ----
    // After a host compare: writes LT/GT/EQ/SO into CR field `field`.
    void SetCRFromFlags(uint32_t field, bool uns) {
        if (uns) { setb(cl); seta(dl); } else { setl(cl); setg(dl); }
        sete(al);
        movzx(eax, al); movzx(ecx, cl); movzx(edx, dl);
        add(eax, eax);
        lea(eax, ptr[rax + rcx * 8]);
        lea(eax, ptr[rax + rdx * 4]);
        mov(ecx, G(kWordXer));
        shr(ecx, 31);
        or_(eax, ecx);
        SetCrField(field);
    }
    // CR field `field` = eax (4 bits).
    void SetCrField(uint32_t field) {
        const uint32_t sh = (7u - field) * 4u;
        if (sh) shl(eax, uint8_t(sh));
        SetBits(kWordCr, 0xFu << sh, eax);
    }
    // Word w = (w & ~mask) | v, v (a scratch register other than ecx) having no bits outside mask.
    void SetBits(uint32_t w, uint32_t mask, const Reg32& v) {
        if (GIn(w)) { and_(GW(w), ~mask); or_(GW(w), v); return; }
        mov(ecx, G(w));
        and_(ecx, ~mask);
        or_(ecx, v);
        SetGpr(w, ecx);
    }
    void CR0(const Reg32& r) { cmp(r, 0); SetCRFromFlags(0, false); }
    // XER.CA = host carry flag (right after the arithmetic; moves do not change the flags)
    void SetCA() {
        setc(cl);
        movzx(ecx, cl);
        shl(ecx, 29);
        mov(edx, ecx);
        SetBits(kWordXer, 1u << 29, edx);
    }
    void CarryIn() { bt(G(kWordXer), 29); } // host carry flag = XER.CA

    // ---- interpreter fallback ----
    void Fallback(uint32_t insn, bool timed) {
        BeforeCall();
        mov(A1.cvt32(), insn);
        mov(A2.cvt32(), curPc);
        if (timed) { lea(A3.cvt32(), ptr[rbp + int32_t(n - idx) + 1]); }
        CoreArg();
        CallFn(reinterpret_cast<const void*>(timed ? reinterpret_cast<uintptr_t>(&FallbackTimed) : reinterpret_cast<uintptr_t>(&detail::Fallback)));
        test(eax, eax);
        jnz(ExitAfter(), T_NEAR);
        AfterCall();
    }
    // Out-of-line: run `insn` in the interpreter, then go on at `back` (or leave).
    // `o`: the cache's state where the inline code branched to `from`.
    void LateFallback(Label& from, Label& back, uint32_t insn, const OutOfLine& o) {
        const uint32_t pc = curPc;
        Label& out = ExitAfter();
        late.push_back([this, &from, &back, &out, insn, pc, o] {
            L(from);
            LateBeforeCall(o);
            mov(A1.cvt32(), insn);
            mov(A2.cvt32(), pc);
            CoreArg();
            CallFn(reinterpret_cast<const void*>(&detail::Fallback));
            test(eax, eax);
            jnz(out, T_NEAR);
            LateAfterCall(o);
            jmp(back, T_NEAR);
        });
    }

    // ---- memory ----
    // EA in r15d.
    void EaD(uint32_t ra, int32_t simm) {
        if (ra && GIn(ra)) lea(r15d, ptr[GReg(ra).cvt64() + simm]);
        else if (ra) { mov(r15d, G(ra)); if (simm) add(r15d, simm); }
        else mov(r15d, uint32_t(simm));
    }
    void EaX(uint32_t ra, uint32_t rb) {
        mov(r15d, G(rb));
        if (ra) add(r15d, G(ra));
    }
    // rcx = the TLB entry's offset in the table; branches to `miss` unless the entry answers for the
    // page of the access's first and last bytes (an access that crosses a page misses).
    void TlbCheck(uint32_t size, bool write, Label& miss) {
        mov(ecx, r15d);
        shr(ecx, 12);
        and_(ecx, kTlbSize - 1u);
        shl(ecx, 5);
        if (size > 1) lea(edx, ptr[r15 + (size - 1u)]); else mov(edx, r15d);
        shr(edx, 12);
        cmp(edx, dword[r12 + rcx + (write ? 4 : 0)]);
        jne(miss, T_NEAR);
        mov(rdx, qword[r12 + rcx + (write ? 16 : 8)]); // host address of the page minus its guest address
    }
    void ReserveCheck(Label& slow) { // a reservation is held: stores go out of line
        cmp(dword[r14], 0);
        jne(slow, T_NEAR);
    }
    // EA in r15d -> eax/rax (zero-extended; byte-reversed to host order unless `swap` is false).
    void EmitRead(uint32_t size, bool swap = true) {
        Label& slow = NewLabel();
        Label& back = NewLabel();
        TlbCheck(size, false, slow);
        switch (size) {
        case 1: movzx(eax, byte[rdx + r15]); break;
        case 2: movzx(eax, word[rdx + r15]); if (swap) rol(ax, 8); break;
        case 4: mov(eax, dword[rdx + r15]); if (swap) bswap(eax); break;
        default: mov(rax, qword[rdx + r15]); if (swap) bswap(rax); break;
        }
        L(back);
        const uint32_t pc = curPc;
        Label& fail = ExitAfter();
        const OutOfLine o = Leave();
        late.push_back([this, &slow, &back, &fail, size, swap, pc, o] {
            L(slow);
            LateBeforeCall(o);
            mov(A1.cvt32(), r15d);
            mov(A2.cvt32(), pc);
            CoreArg();
            const void* fn = size == 1 ? reinterpret_cast<const void*>(&SlowRead<1>) : size == 2 ? reinterpret_cast<const void*>(&SlowRead<2>) :
                             size == 4 ? reinterpret_cast<const void*>(&SlowRead<4>) : reinterpret_cast<const void*>(&SlowRead<8>);
            CallFn(fn);
            cmp(dword[rbx + GOFF(jitFail)], 0);
            jne(fail, T_NEAR);
            LateAfterCall(o);
            if (!swap) { if (size == 2) rol(ax, 8); else if (size == 4) bswap(eax); }
            jmp(back, T_NEAR);
        });
    }
    // EA in r15d, value in eax/rax (host order; byte-reversed in memory unless `swap` is false).
    void EmitWrite(uint32_t size, bool swap = true) {
        Label& slow = NewLabel();
        Label& back = NewLabel();
        ReserveCheck(slow);
        TlbCheck(size, true, slow);
        switch (size) {
        case 1: mov(byte[rdx + r15], al); break;
        case 2: mov(ecx, eax); if (swap) rol(cx, 8); mov(word[rdx + r15], cx); break;
        case 4: mov(ecx, eax); if (swap) bswap(ecx); mov(dword[rdx + r15], ecx); break;
        default: mov(rcx, rax); if (swap) bswap(rcx); mov(qword[rdx + r15], rcx); break;
        }
        L(back);
        const uint32_t pc = curPc;
        Label& fail = ExitAfter();
        const OutOfLine o = Leave();
        late.push_back([this, &slow, &back, &fail, size, swap, pc, o] {
            L(slow);
            LateBeforeCall(o);
            if (!swap) { if (size == 2) rol(ax, 8); else if (size == 4) bswap(eax); }
            mov(A3, rax);
            mov(A1.cvt32(), r15d);
            mov(A2.cvt32(), pc);
            CoreArg();
            const void* fn = size == 1 ? reinterpret_cast<const void*>(&SlowWrite<1>) : size == 2 ? reinterpret_cast<const void*>(&SlowWrite<2>) :
                             size == 4 ? reinterpret_cast<const void*>(&SlowWrite<4>) : reinterpret_cast<const void*>(&SlowWrite<8>);
            CallFn(fn);
            cmp(dword[rbx + GOFF(jitFail)], 0);
            jne(fail, T_NEAR);
            LateAfterCall(o);
            jmp(back, T_NEAR);
        });
    }
    // A helper that takes (core, ea, pc[, A3 = eax]) and may fail.
    void CallMemHelper(const void* fn, bool a3) {
        BeforeCall();
        if (a3) mov(A3.cvt32(), eax);
        mov(A1.cvt32(), r15d);
        mov(A2.cvt32(), curPc);
        CoreArg();
        CallFn(fn);
        FailCheck();
        AfterCall();
    }

    bool Load(uint32_t rd, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, uint32_t size, bool sext, bool update) {
        if (update && (ra == 0 || ra == rd)) return false;
        if (indexed) EaX(ra, rb); else EaD(ra, simm);
        EmitRead(size);
        if (sext) movsx(eax, ax);
        SetGpr(rd, eax);
        if (update) SetGpr(ra, r15d);
        return true;
    }
    bool Store(uint32_t rs, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, uint32_t size, bool update) {
        if (update && ra == 0) return false;
        if (indexed) EaX(ra, rb); else EaD(ra, simm);
        mov(eax, G(rs));
        EmitWrite(size);
        if (update) SetGpr(ra, r15d);
        return true;
    }
    // lmw / stmw: one TLB check for the whole range, then straight-line word moves. Anything else
    // (page crossing, miss, fault) runs the instruction in the interpreter.
    void MultiWord(uint32_t insn, uint32_t rd, uint32_t ra, int32_t simm, bool load) {
        const uint32_t bytes = (32u - rd) * 4u;
        Label& slow = NewLabel();
        Label& back = NewLabel();
        EaD(ra, simm);
        if (!load) ReserveCheck(slow);
        TlbCheck(bytes, !load, slow);
        add(rdx, r15);
        const OutOfLine o = Leave();
        for (uint32_t r = rd; r < 32; r++) {
            const int32_t off = int32_t((r - rd) * 4u);
            if (load) { mov(eax, dword[rdx + off]); bswap(eax); SetGpr(r, eax); }
            else { mov(eax, G(r)); bswap(eax); mov(dword[rdx + off], eax); }
        }
        L(back);
        LateFallback(slow, back, insn, o);
    }
    void Dcbz(uint32_t ra, uint32_t rb) {
        Label& slow = NewLabel();
        Label& back = NewLabel();
        EaX(ra, rb);
        and_(r15d, 0xFFFFFFE0u);
        ReserveCheck(slow);
        TlbCheck(1, true, slow);
        add(rdx, r15);
        xorps(xmm0, xmm0);
        movups(xword[rdx], xmm0);
        movups(xword[rdx + 16], xmm0);
        L(back);
        const uint32_t pc = curPc;
        Label& fail = ExitAfter();
        const OutOfLine o = Leave();
        late.push_back([this, &slow, &back, &fail, pc, o] {
            L(slow);
            LateBeforeCall(o);
            mov(A1.cvt32(), r15d);
            mov(A2.cvt32(), pc);
            CoreArg();
            CallFn(reinterpret_cast<const void*>(&detail::Dcbz));
            cmp(dword[rbx + GOFF(jitFail)], 0);
            jne(fail, T_NEAR);
            LateAfterCall(o);
            jmp(back, T_NEAR);
        });
    }
    // Instructions executed before this one in this run of compiled code -> eax.
    void RanSoFar() {
        mov(eax, dword[rbx + GOFF(jitMark)]);
        sub(eax, ebp);
        sub(eax, int32_t(n - idx) + 1);
    }
    // Timebase ticks not yet added for those instructions -> eax.
    void TicksSoFar() {
        RanSoFar();
        if (S->tbDiv > 1u) {
            add(eax, dword[rbx + GOFF(tbFrac)]);
            xor_(edx, edx);
            mov(ecx, S->tbDiv);
            div(ecx);
        }
    }
    // Guest timebase as of this instruction -> rdx. All three Espresso cores share one 62.15625 MHz
    // timebase clock: keep mftb causally monotonic across cores even inside a parallel slice.
    void TimeBase() {
        TicksSoFar();
        mov(eax, eax);
        add(rax, qword[rbx + GOFF(tb)]);
        mov(rdx, rax);
        Label& done = NewLabel();
        Label& again = NewLabel();
        Label& useOld = NewLabel();
        mov(rcx, qword[rbx + GOFF(sharedTb)]);
        test(rcx, rcx);
        jz(done, T_NEAR);
        mov(rax, qword[rcx]);
        L(again);
        cmp(rax, rdx);
        jae(useOld, T_NEAR);
        lock(); cmpxchg(qword[rcx], rdx); // [rcx] == rax ? [rcx] = rdx : rax = [rcx]
        jne(again, T_NEAR);
        jmp(done, T_NEAR);
        L(useOld);
        mov(rdx, rax);
        L(done);
    }
    // sc / rfi / mtmsr: the interpreter runs it and re-selects the block key and data TLB; then on to
    // the next block through the lookup table, or back to the run loop.
    void MsrChange(uint32_t insn) {
        BeforeCall(); // (the block ends here: nothing is loaded again)
        mov(A1.cvt32(), insn);
        mov(A2.cvt32(), curPc);
        CoreArg();
        CallFn(reinterpret_cast<const void*>(&FallbackMsr));
        Budget();
        test(eax, eax);
        jnz(static_cast<const void*>(S->exit));
        mov(r12, qword[rbx + GOFF(jitTlb)]);
        mov(eax, dword[rbx + GOFF(pc)]);
        DispatchInline();
    }

    // ---- floating point ----
    // A cached FPR holds ps0 in its low lane and ps1 in its high lane, so the paired-single forms work
    // on both lanes with one packed instruction (each lane rounds exactly as the scalar form would).
    void RoundSingle(const Xmm& x) { cvtsd2ss(x, x); cvtss2sd(x, x); }
    void RoundPair(const Xmm& x) { cvtpd2ps(x, x); cvtps2pd(x, x); }
    void NegXmm(const Xmm& x) { movq(rax, x); btc(rax, 63); movq(x, rax); }
    void SignMask(const Xmm& x) { mov(rax, 0x8000000000000000ull); movq(x, rax); movddup(x, x); } // both lanes
    void One(const Xmm& x) { mov(rax, 0x3FF0000000000000ull); movq(x, rax); }
    // xo5 arithmetic shared by opcodes 59/63 (one lane): a = x0, b = x1, c = x2 -> x0
    bool FpArith(uint32_t xo5, const Xmm& a, const Xmm& b, const Xmm& c) {
        switch (xo5) {
        case 18: divsd(a, b); return true;
        case 20: subsd(a, b); return true;
        case 21: addsd(a, b); return true;
        case 25: mulsd(a, c); return true;
        case 28: vfmsub213sd(a, c, b); return true;  // a*c - b, fused
        case 29: vfmadd213sd(a, c, b); return true;  // a*c + b, fused
        case 30: vfmsub213sd(a, c, b); NegXmm(a); return true; // -(a*c - b): fused, then negated (keeps -0)
        case 31: vfmadd213sd(a, c, b); NegXmm(a); return true; // -(a*c + b)
        default: return false;
        }
    }
    // The same on both lanes (opcode 4).
    void PairArith(uint32_t xo5, const Xmm& a, const Xmm& b, const Xmm& c) {
        switch (xo5) {
        case 18: divpd(a, b); break;
        case 20: subpd(a, b); break;
        case 21: addpd(a, b); break;
        case 25: mulpd(a, c); break;
        case 28: vfmsub213pd(a, c, b); break;
        case 29: vfmadd213pd(a, c, b); break;
        case 30: vfmsub213pd(a, c, b); SignMask(xmm5); xorpd(a, xmm5); break;
        default: vfmadd213pd(a, c, b); SignMask(xmm5); xorpd(a, xmm5); break;
        }
    }
    static bool Fused(uint32_t xo5) { return xo5 >= 28 && xo5 <= 31; }
    static bool UsesB(uint32_t xo5) { return xo5 != 25; }
    static bool UsesC(uint32_t xo5) { return xo5 == 25 || xo5 >= 28; }

    bool FpLoad(uint32_t fd, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, bool dbl, bool update) {
        if (update && ra == 0) return false;
        if (indexed) EaX(ra, rb); else EaD(ra, simm);
        EmitRead(dbl ? 8 : 4);
        if (dbl) SetF0Bits(fd, rax);
        else {
            movd(xmm0, eax);
            cvtss2sd(xmm0, xmm0);
            SetBoth(fd, xmm0);
        }
        if (update) SetGpr(ra, r15d);
        return true;
    }
    // kind: 0 = single, 1 = double, 2 = stfiwx
    bool FpStore(uint32_t fs, uint32_t ra, bool indexed, uint32_t rb, int32_t simm, int kind, bool update) {
        if (update && ra == 0) return false;
        if (indexed) EaX(ra, rb); else EaD(ra, simm);
        if (kind == 0) { LoadF0(xmm0, fs); cvtsd2ss(xmm0, xmm0); movd(eax, xmm0); }
        else if (kind == 1) GetF0Bits(rax, fs);
        else if (FIn(fs)) movd(eax, FReg(fs));
        else mov(eax, dword[rbx + F0(fs)]);
        EmitWrite(kind == 1 ? 8 : 4);
        if (update) SetGpr(ra, r15d);
        return true;
    }
    // psq_l / psq_lu / psq_st / psq_stu. The quantisation type lives in a GQR and is checked at run
    // time: plain floats (nearly every use) are moved inline, scaled integers go to PsqSlow.
    bool Psq(uint32_t insn, bool load, bool update) {
        const uint32_t fr = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, i = (insn >> 12) & 7u;
        const bool one = ((insn >> 15) & 1u) != 0;
        int32_t d = int32_t(insn & 0xFFFu);
        if (d & 0x800) d |= ~0xFFF;
        if (update && ra == 0) return false;
        const uint32_t bytes = one ? 4u : 8u;
        Label& slow = NewLabel();
        Label& back = NewLabel();
        EaD(ra, d);
        test(dword[rbx + GOFF(gqr) + int32_t(i * 4u)], load ? 0x00040000u : 0x00000004u);
        jnz(slow, T_NEAR);
        if (!load) ReserveCheck(slow);
        TlbCheck(bytes, !load, slow);
        add(rdx, r15);
        const OutOfLine o = Leave(); // (before the inline path's write of fr)
        if (load) {
            mov(eax, dword[rdx]); bswap(eax); movd(xmm0, eax); cvtss2sd(xmm0, xmm0);
            if (one) One(xmm1);
            else { mov(eax, dword[rdx + 4]); bswap(eax); movd(xmm1, eax); cvtss2sd(xmm1, xmm1); }
            unpcklpd(xmm0, xmm1);
            SetPair(fr, xmm0);
        } else if (one) {
            LoadF0(xmm0, fr); cvtsd2ss(xmm0, xmm0); movd(eax, xmm0); bswap(eax); mov(dword[rdx], eax);
        } else {
            LoadPair(xmm0, fr); cvtpd2ps(xmm0, xmm0); movq(rax, xmm0);
            mov(rcx, rax); shr(rcx, 32);
            bswap(eax); mov(dword[rdx], eax);
            bswap(ecx); mov(dword[rdx + 4], ecx);
        }
        L(back);
        const uint32_t pc = curPc;
        Label& fail = ExitAfter();
        late.push_back([this, &slow, &back, &fail, pc, insn, o] {
            L(slow);
            LateBeforeCall(o);
            mov(A3.cvt32(), insn);
            mov(A1.cvt32(), r15d);
            mov(A2.cvt32(), pc);
            CoreArg();
            CallFn(reinterpret_cast<const void*>(&PsqSlow));
            cmp(dword[rbx + GOFF(jitFail)], 0);
            jne(fail, T_NEAR);
            LateAfterCall(o);
            jmp(back, T_NEAR);
        });
        if (update) SetGpr(ra, r15d);
        return true;
    }

    bool Op59(uint32_t insn) {
        const uint32_t xo = (insn >> 1) & 31u, fd = (insn >> 21) & 31u, fa = (insn >> 16) & 31u, fb = (insn >> 11) & 31u, fc = (insn >> 6) & 31u;
        if (xo == 24) { // fres
            One(xmm0);
            divsd(xmm0, F0op(fb));
        } else {
            if (!(xo == 18 || xo == 20 || xo == 21 || xo == 25 || Fused(xo))) return false;
            if (Fused(xo) && !S->fma) return false;
            LoadF0(xmm0, fa);
            if (UsesB(xo)) LoadF0(xmm1, fb);
            if (UsesC(xo)) LoadF0(xmm2, fc);
            FpArith(xo, xmm0, xmm1, xmm2);
        }
        RoundSingle(xmm0);
        SetBoth(fd, xmm0);
        return true;
    }

    bool Op63(uint32_t insn) {
        const uint32_t xo5 = (insn >> 1) & 31u, xo10 = (insn >> 1) & 1023u;
        const uint32_t fd = (insn >> 21) & 31u, fa = (insn >> 16) & 31u, fb = (insn >> 11) & 31u, fc = (insn >> 6) & 31u;
        if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 25 || Fused(xo5)) {
            if (Fused(xo5) && !S->fma) return false;
            LoadF0(xmm0, fa);
            if (UsesB(xo5)) LoadF0(xmm1, fb);
            if (UsesC(xo5)) LoadF0(xmm2, fc);
            FpArith(xo5, xmm0, xmm1, xmm2);
            SetF0(fd, xmm0);
            return true;
        }
        if (xo5 == 23) { // fsel: a >= 0 (ordered) ? c : b
            Label& keepB = NewLabel();
            LoadF0(xmm0, fa);
            xorpd(xmm3, xmm3);
            ucomisd(xmm0, xmm3);
            GetF0Bits(rax, fb);
            jb(keepB, T_NEAR); // less, or unordered
            GetF0Bits(rax, fc);
            L(keepB);
            SetF0Bits(fd, rax);
            return true;
        }
        if (xo5 == 26) { // frsqrte (exact, as the interpreter)
            sqrtsd(xmm1, F0op(fb));
            One(xmm0);
            divsd(xmm0, xmm1);
            SetF0(fd, xmm0);
            return true;
        }
        switch (xo10) {
        case 0: case 32: { // fcmpu / fcmpo
            Label& un = NewLabel();
            Label& lt = NewLabel();
            Label& eq = NewLabel();
            Label& done = NewLabel();
            LoadF0(xmm0, fa);
            ucomisd(xmm0, F0op(fb));
            jp(un, T_NEAR);
            jb(lt, T_NEAR);
            je(eq, T_NEAR);
            mov(eax, 4u); jmp(done, T_NEAR);
            L(un); mov(eax, 1u); jmp(done, T_NEAR);
            L(lt); mov(eax, 8u); jmp(done, T_NEAR);
            L(eq); mov(eax, 2u);
            L(done);
            SetCrField((insn >> 23) & 7u);
            return true;
        }
        case 12: // frsp
            LoadF0(xmm0, fb);
            RoundSingle(xmm0);
            SetF0(fd, xmm0);
            return true;
        case 15: { // fctiwz: toward zero, saturated, NaN -> 0x80000000 (fctiw, by the FPSCR's mode, goes to the interpreter)
            Label& done = NewLabel();
            LoadF0(xmm0, fb);
            cvttsd2si(eax, xmm0); // 0x80000000 when out of range or NaN
            cmp(eax, 0x80000000u);
            jne(done, T_NEAR);
            xorpd(xmm1, xmm1);
            ucomisd(xmm0, xmm1);
            jbe(done, T_NEAR); // negative, zero or unordered: 0x80000000 is right
            mov(eax, 0x7FFFFFFFu);
            L(done);
            mov(ecx, 0xFFF80000u);
            shl(rcx, 32);
            or_(rax, rcx);
            SetF0Bits(fd, rax);
            return true;
        }
        case 40:  GetF0Bits(rax, fb); btc(rax, 63); SetF0Bits(fd, rax); return true; // fneg
        case 72:  GetF0Bits(rax, fb); SetF0Bits(fd, rax); return true;               // fmr
        case 136: GetF0Bits(rax, fb); bts(rax, 63); SetF0Bits(fd, rax); return true; // fnabs
        case 264: GetF0Bits(rax, fb); btr(rax, 63); SetF0Bits(fd, rax); return true; // fabs
        case 583: mov(eax, dword[rbx + GOFF(fpscr)]); SetF0Bits(fd, rax); return true; // mffs
        case 711: { // mtfsf
            const uint32_t fm = (insn >> 17) & 0xFFu;
            uint32_t mask = 0;
            for (int i = 0; i < 8; i++) if (fm & (1u << i)) mask |= 0xFu << (i * 4);
            if (mask == 0u) return true;
            if (FIn(fb)) movd(eax, FReg(fb)); else mov(eax, dword[rbx + F0(fb)]);
            if (mask == 0xFFFFFFFFu) { mov(dword[rbx + GOFF(fpscr)], eax); return true; }
            and_(eax, mask);
            mov(ecx, dword[rbx + GOFF(fpscr)]);
            and_(ecx, ~mask);
            or_(ecx, eax);
            mov(dword[rbx + GOFF(fpscr)], ecx);
            return true;
        }
        case 38: or_(dword[rbx + GOFF(fpscr)], 1u << (31u - fd)); return true;     // mtfsb1
        case 70: and_(dword[rbx + GOFF(fpscr)], ~(1u << (31u - fd))); return true; // mtfsb0
        case 134: { // mtfsfi
            const uint32_t bf = (insn >> 23) & 7u, imm = (insn >> 12) & 0xFu, sh = (7u - bf) * 4u;
            mov(eax, dword[rbx + GOFF(fpscr)]);
            and_(eax, ~(0xFu << sh));
            if (imm) or_(eax, imm << sh);
            mov(dword[rbx + GOFF(fpscr)], eax);
            return true;
        }
        default: return false;
        }
    }

    // Paired singles, both lanes at once: a = x0, b = x1, c = x2 -> x0.
    bool Op4(uint32_t insn) {
        const uint32_t xo6 = (insn >> 1) & 63u, xo5 = (insn >> 1) & 31u, xo10 = (insn >> 1) & 1023u;
        const uint32_t fd = (insn >> 21) & 31u, fa = (insn >> 16) & 31u, fb = (insn >> 11) & 31u, fc = (insn >> 6) & 31u;
        if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) return false;
        if (xo10 == 1014) return false; // dcbz_l is handled before the FP check
        auto store = [&](bool round) {
            if (round) RoundPair(xmm0);
            SetPair(fd, xmm0);
        };
        if (Fused(xo5) || xo5 == 14 || xo5 == 15) { if (!S->fma) return false; }
        switch (xo5) {
        case 18: case 20: case 21: case 25: case 28: case 29: case 30: case 31:
            LoadPair(xmm0, fa);
            if (UsesB(xo5)) LoadPair(xmm1, fb);
            if (UsesC(xo5)) LoadPair(xmm2, fc);
            PairArith(xo5, xmm0, xmm1, xmm2);
            store(true);
            return true;
        case 10: // ps_sum0: (a0 + b1, c1)
            LoadF0(xmm0, fa); LoadF1(xmm1, fb); addsd(xmm0, xmm1);
            LoadPair(xmm2, fc); movsd(xmm2, xmm0); movapd(xmm0, xmm2);
            store(true); return true;
        case 11: // ps_sum1: (c0, a0 + b1)
            LoadF0(xmm1, fa); LoadF1(xmm2, fb); addsd(xmm1, xmm2);
            LoadF0(xmm0, fc); unpcklpd(xmm0, xmm1);
            store(true); return true;
        case 12: case 13: // ps_muls0 / ps_muls1
            LoadPair(xmm0, fa);
            if (xo5 == 12) LoadF0(xmm2, fc); else LoadF1(xmm2, fc);
            unpcklpd(xmm2, xmm2);
            mulpd(xmm0, xmm2); store(true); return true;
        case 14: case 15: // ps_madds0 / ps_madds1
            LoadPair(xmm0, fa); LoadPair(xmm1, fb);
            if (xo5 == 14) LoadF0(xmm2, fc); else LoadF1(xmm2, fc);
            unpcklpd(xmm2, xmm2);
            vfmadd213pd(xmm0, xmm2, xmm1); store(true); return true;
        default: break;
        }
        switch (xo10) { // on the bits of both lanes
        case 40:  LoadPair(xmm0, fb); SignMask(xmm5); xorpd(xmm0, xmm5); store(false); return true;                   // ps_neg
        case 72:  LoadPair(xmm0, fb); store(false); return true;                                                     // ps_mr
        case 136: LoadPair(xmm0, fb); SignMask(xmm5); orpd(xmm0, xmm5); store(false); return true;                    // ps_nabs
        case 264: LoadPair(xmm0, fb); SignMask(xmm5); andnpd(xmm5, xmm0); movapd(xmm0, xmm5); store(false); return true; // ps_abs
        case 528: LoadPair(xmm0, fa); LoadPair(xmm1, fb); unpcklpd(xmm0, xmm1); break;                // ps_merge00: (a0, b0)
        case 560: LoadPair(xmm0, fa); LoadPair(xmm1, fb); movsd(xmm1, xmm0); movapd(xmm0, xmm1); break; // ps_merge01: (a0, b1)
        case 592: LoadPair(xmm0, fa); LoadPair(xmm1, fb); shufpd(xmm0, xmm1, 1); break;               // ps_merge10: (a1, b0)
        case 624: LoadPair(xmm0, fa); LoadPair(xmm1, fb); unpckhpd(xmm0, xmm1); break;                // ps_merge11: (a1, b1)
        default: return false;
        }
        store(false);
        return true;
    }

    // ---- branches ----
    // kind: 0 = constant target, 1 = LR, 2 = CTR. Returns true when the block ends here.
    bool Branch(uint32_t bo, uint32_t bi, bool lk, int kind, uint32_t target) {
        const bool uncond = (bo & 0x14u) == 0x14u;
        Label& skip = NewLabel();
        if (!(bo & 4u)) {
            sub(GW(kWordCtr), 1);
            if (bo & 2u) jnz(skip, T_NEAR); else jz(skip, T_NEAR); // bo & 2: branch when CTR reaches 0
        }
        if (!(bo & 0x10u)) {
            bt(G(kWordCr), 31u - bi);
            if (bo & 8u) jnc(skip, T_NEAR); else jc(skip, T_NEAR);
        }
        const Cached keepLoaded = loaded, keepDirty = dirty; // (the way on: the taken one may change them)
        if (kind) { mov(eax, G(kind == 1 ? kWordLr : kWordCtr)); and_(eax, 0xFFFFFFFCu); }
        if (lk) SetGprImm(kWordLr, curPc + 4u);
        const uint32_t t = (target - pc0) / 4u;
        if (kind == 0 && target == pc0 && head) {
            // Back to the block's start: round again without leaving, while the budget lasts.
            Budget();
            Label& out = NewLabel();
            test(ebp, ebp);
            js(out, T_NEAR);
            sub(ebp, n);
            jmp(*head, T_NEAR);
            const Cached d = joinDirty;
            Label* stop = budgetExit;
            late.push_back([this, &out, d, stop] { L(out); WriteBack(d); jmp(*stop, T_NEAR); });
        } else if (kind == 0 && target > curPc && t < n && (target & 3u) == 0 && targets[t]) {
            // Forward within the block: on to that instruction, the ones jumped over given back.
            if (t - idx - 1u) add(ebp, int32_t(t - idx - 1u));
            jmp(*targets[t], T_NEAR);
        } else {
            Flush();
            Budget();
            if (kind) DispatchInline(); else LinkExit(target);
        }
        L(skip);
        Seen();
        loaded = keepLoaded;
        dirty = keepDirty;
        return uncond;
    }

    static bool IsTimed(uint32_t insn) {
        if ((insn >> 26) != 31u) return false;
        const uint32_t xo = (insn >> 1) & 1023u;
        if (xo == 371) return true;
        if (xo != 339 && xo != 467) return false;
        const uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
        return spr == 22 || spr == 268 || spr == 269 || spr == 284 || spr == 285;
    }

    // rd = f(ra, rb) through eax, then the record and carry forms.
    void ResultRd(uint32_t rd, bool rc) { SetGpr(rd, eax); if (rc) CR0(eax); }

    bool Op31(uint32_t insn) {
        const uint32_t xo = (insn >> 1) & 1023u;
        const uint32_t rd = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, rb = (insn >> 11) & 31u;
        const bool rc = (insn & 1u) != 0;
        auto A = [&]() -> const Operand& { return G(ra); };
        auto B = [&]() -> const Operand& { return G(rb); };
        auto Sv = [&]() -> const Operand& { return G(rd); }; // rS of the logical forms
        // rd = f(ra, rb) forms that the interpreter accepts with and without OE (XER.OV is not kept)
        switch (xo & ~0x200u) {
        case 8:   mov(eax, A()); not_(eax); stc(); adc(eax, B()); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;   // subfc
        case 10:  mov(eax, A()); add(eax, B()); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;                    // addc
        case 40:  mov(eax, B()); sub(eax, A()); ResultRd(rd, rc); return true;                                                             // subf
        case 104: mov(eax, A()); neg(eax); ResultRd(rd, rc); return true;                                                                  // neg
        case 136: mov(eax, A()); not_(eax); CarryIn(); adc(eax, B()); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true; // subfe
        case 138: mov(eax, A()); CarryIn(); adc(eax, B()); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;            // adde
        case 200: mov(eax, A()); not_(eax); CarryIn(); adc(eax, 0); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;   // subfze
        case 202: mov(eax, A()); CarryIn(); adc(eax, 0); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;              // addze
        case 232: mov(eax, A()); not_(eax); CarryIn(); adc(eax, -1); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;  // subfme
        case 234: mov(eax, A()); CarryIn(); adc(eax, -1); SetGpr(rd, eax); SetCA(); if (rc) CR0(eax); return true;             // addme
        case 235: mov(eax, A()); imul(eax, B()); ResultRd(rd, rc); return true;                                                           // mullw
        case 266: mov(eax, A()); add(eax, B()); ResultRd(rd, rc); return true;                                                            // add
        case 459: { // divwu: 0 on divide by zero
            Label& zero = NewLabel(); Label& done = NewLabel();
            mov(ecx, B()); test(ecx, ecx); jz(zero, T_NEAR);
            mov(eax, A()); xor_(edx, edx); div(ecx); jmp(done, T_NEAR);
            L(zero); xor_(eax, eax);
            L(done);
            ResultRd(rd, rc);
            return true;
        }
        case 491: { // divw: 0 on divide by zero and on INT_MIN / -1
            Label& zero = NewLabel(); Label& go = NewLabel(); Label& done = NewLabel();
            mov(ecx, B()); mov(eax, A());
            test(ecx, ecx); jz(zero, T_NEAR);
            cmp(eax, 0x80000000u); jne(go, T_NEAR);
            cmp(ecx, -1); je(zero, T_NEAR);
            L(go); cdq(); idiv(ecx); jmp(done, T_NEAR);
            L(zero); xor_(eax, eax);
            L(done);
            ResultRd(rd, rc);
            return true;
        }
        default: break;
        }
        switch (xo) {
        case 0:  mov(eax, A()); cmp(eax, B()); SetCRFromFlags((insn >> 23) & 7u, false); return true; // cmp
        case 32: mov(eax, A()); cmp(eax, B()); SetCRFromFlags((insn >> 23) & 7u, true); return true;  // cmpl
        case 11: mov(eax, A()); mul(B()); mov(eax, edx); ResultRd(rd, rc); return true;               // mulhwu
        case 75: mov(eax, A()); imul(B()); mov(eax, edx); ResultRd(rd, rc); return true;              // mulhw
        case 19: mov(eax, G(kWordCr)); SetGpr(rd, eax); return true;             // mfcr
        case 144: { // mtcrf
            const uint32_t crm = (insn >> 12) & 0xFFu;
            uint32_t mask = 0;
            for (int i = 0; i < 8; i++) if (crm & (1u << i)) mask |= 0xFu << (i * 4);
            mov(eax, Sv());
            if (mask == 0xFFFFFFFFu) { SetGpr(kWordCr, eax); return true; }
            and_(eax, mask);
            SetBits(kWordCr, mask, eax);
            return true;
        }
        case 24:  mov(eax, Sv()); mov(ecx, B()); and_(ecx, 63); shl(rax, cl); SetGpr(ra, eax); if (rc) CR0(eax); return true; // slw
        case 536: mov(eax, Sv()); mov(ecx, B()); and_(ecx, 63); shr(rax, cl); SetGpr(ra, eax); if (rc) CR0(eax); return true; // srw
        case 792: { // sraw: CA when the value is negative and ones were shifted out
            mov(eax, Sv()); movsxd(rax, eax);
            mov(ecx, B()); and_(ecx, 63);
            mov(rdx, rax); sar(rdx, cl);
            mov(r15, rdx); shl(r15, cl);
            cmp(r15, rax); setne(cl);
            shr(eax, 31); and_(cl, al);
            movzx(ecx, cl);
            SetGpr(ra, edx);
            shl(ecx, 29);
            mov(eax, ecx);
            SetBits(kWordXer, 1u << 29, eax);
            if (rc) CR0(edx);
            return true;
        }
        case 824: { // srawi
            const uint32_t sh = rb;
            mov(eax, Sv());
            if (sh == 0) {
                SetGpr(ra, eax);
                and_(GW(kWordXer), ~(1u << 29));
            } else {
                test(eax, (1u << sh) - 1u);
                setne(cl);
                mov(edx, eax); shr(edx, 31); and_(cl, dl);
                sar(eax, uint8_t(sh));
                SetGpr(ra, eax);
                movzx(ecx, cl); shl(ecx, 29);
                mov(edx, ecx);
                SetBits(kWordXer, 1u << 29, edx);
            }
            if (rc) CR0(eax);
            return true;
        }
        case 26: { // cntlzw
            mov(ecx, 0xFFFFFFFFu);
            bsr(edx, Sv());
            cmovz(edx, ecx);
            mov(eax, 31);
            sub(eax, edx);
            SetGpr(ra, eax);
            if (rc) CR0(eax);
            return true;
        }
        case 922: // extsh (little-endian host: low half first)
            if (GIn(rd)) movsx(eax, GReg(rd).cvt16()); else movsx(eax, word[rbx + Gpr(rd)]);
            SetGpr(ra, eax); if (rc) CR0(eax); return true;
        case 954: // extsb
            if (GIn(rd)) movsx(eax, GReg(rd).cvt8()); else movsx(eax, byte[rbx + Gpr(rd)]);
            SetGpr(ra, eax); if (rc) CR0(eax); return true;
        case 28:  mov(eax, Sv()); and_(eax, B()); break;                    // and
        case 60:  mov(eax, B()); not_(eax); and_(eax, Sv()); break;         // andc
        case 124: mov(eax, Sv()); or_(eax, B()); not_(eax); break;          // nor
        case 284: mov(eax, Sv()); xor_(eax, B()); not_(eax); break;         // eqv
        case 316: mov(eax, Sv()); xor_(eax, B()); break;                    // xor
        case 412: mov(eax, B()); not_(eax); or_(eax, Sv()); break;          // orc
        case 444: mov(eax, Sv()); if (rd != rb) or_(eax, B()); break;       // or (mr)
        case 476: mov(eax, Sv()); and_(eax, B()); not_(eax); break;         // nand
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
        case 534: EaX(ra, rb); EmitRead(4, false); SetGpr(rd, eax); return true;  // lwbrx
        case 790: EaX(ra, rb); EmitRead(2, false); SetGpr(rd, eax); return true;  // lhbrx
        case 662: EaX(ra, rb); mov(eax, Sv()); EmitWrite(4, false); return true;                 // stwbrx
        case 918: EaX(ra, rb); mov(eax, Sv()); EmitWrite(2, false); return true;                 // sthbrx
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
        case 83: mov(eax, dword[rbx + GOFF(msr)]); SetGpr(rd, eax); return true; // mfmsr
        case 1014: Dcbz(ra, rb); return true;
        case 371: { // mftb
            const uint32_t tbr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
            TimeBase();
            if (tbr == 269) shr(rdx, 32);
            SetGpr(rd, edx);
            return true;
        }
        case 20: { // lwarx
            EaX(ra, rb);
            CallMemHelper(reinterpret_cast<const void*>(&Lwarx), false);
            SetGpr(rd, eax);
            return true;
        }
        case 150: { // stwcx.: CR0 = stored << 1 | SO
            EaX(ra, rb);
            mov(eax, Sv());
            CallMemHelper(reinterpret_cast<const void*>(&Stwcx), true);
            add(eax, eax);
            mov(ecx, G(kWordXer));
            shr(ecx, 31);
            or_(eax, ecx);
            SetCrField(0);
            return true;
        }
        case 339: { // mfspr
            const uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
            const int32_t g = spr == 1 ? int32_t(kWordXer) : spr == 8 ? int32_t(kWordLr) : spr == 9 ? int32_t(kWordCtr) : -1;
            if (g >= 0) { mov(eax, G(uint32_t(g))); SetGpr(rd, eax); return true; }
            if (spr == 22) { // DEC: current decrementer minus elapsed timebase ticks in this slice
                TicksSoFar();
                mov(ecx, dword[rbx + GOFF(dec)]);
                sub(ecx, eax);
                SetGpr(rd, ecx);
                return true;
            }
            if (spr == 268 || spr == 269 || spr == 284 || spr == 285) {
                TimeBase();
                if (spr & 1u) shr(rdx, 32);
                SetGpr(rd, edx);
                return true;
            }
            if (spr == 905) { // UWPAR: the write-gather pipe address, "buffer not empty" always clear
                mov(eax, dword[rbx + GOFF(wpar)]);
                and_(eax, 0xFFFFFFFCu);
                SetGpr(rd, eax);
                return true;
            }
            if (spr == 904) { SetGprImm(rd, 0); return true; } // DMA queue idle
            const uint32_t off = SprOffset(spr, false);
            if (off == 0xFFFFFFFFu) return false;
            mov(eax, dword[rbx + int32_t(off)]);
            SetGpr(rd, eax);
            return true;
        }
        case 467: { // mtspr
            const uint32_t spr = ((insn >> 16) & 31u) | (((insn >> 11) & 31u) << 5);
            const int32_t g = spr == 1 ? int32_t(kWordXer) : spr == 8 ? int32_t(kWordLr) : spr == 9 ? int32_t(kWordCtr) : -1;
            if (g >= 0) { mov(eax, Sv()); SetGpr(uint32_t(g), eax); return true; }
            const uint32_t off = SprOffset(spr, true);
            if (off == 0xFFFFFFFFu) return false;
            mov(eax, Sv());
            mov(dword[rbx + int32_t(off)], eax);
            return true;
        }
        default: return false;
        }
        // the logical forms: ra = eax
        SetGpr(ra, eax);
        if (rc) CR0(eax);
        return true;
    }

    // Emits one guest instruction. Returns true when the block ends with it.
    bool Insn(uint32_t insn) {
        const uint32_t op = insn >> 26;
        const uint32_t rd = (insn >> 21) & 31u, ra = (insn >> 16) & 31u, rb = (insn >> 11) & 31u;
        const int32_t  simm = int16_t(insn & 0xFFFFu);
        const uint32_t uimm = insn & 0xFFFFu;
        const bool rc = (insn & 1u) != 0;
        auto A = [&]() -> const Operand& { return G(ra); };
        bool done = false;
        switch (op) {
        case 4:
            if (((insn >> 1) & 1023u) == 1014u) { Dcbz(ra, rb); done = true; }
            else done = fpOn && Op4(insn);
            break;
        case 7:  mov(eax, A()); imul(eax, eax, simm); SetGpr(rd, eax); done = true; break; // mulli
        case 8:  mov(eax, A()); not_(eax); stc(); adc(eax, simm); SetGpr(rd, eax); SetCA(); done = true; break; // subfic
        case 10: mov(eax, A()); cmp(eax, uimm); SetCRFromFlags((insn >> 23) & 7u, true); done = true; break;  // cmpli
        case 11: mov(eax, A()); cmp(eax, simm); SetCRFromFlags((insn >> 23) & 7u, false); done = true; break; // cmpi
        case 12: case 13: // addic / addic.
            mov(eax, A()); add(eax, simm); SetGpr(rd, eax); SetCA();
            if (op == 13) CR0(eax);
            done = true; break;
        case 14: case 15: { // addi / addis
            const int32_t imm = (op == 14) ? simm : int32_t(uimm << 16);
            if (ra) { mov(eax, A()); if (imm) add(eax, imm); SetGpr(rd, eax); }
            else SetGprImm(rd, uint32_t(imm));
            done = true; break;
        }
        case 16: {
            const int32_t bd = int32_t(int16_t(insn & 0xFFFCu));
            const uint32_t target = (insn & 2u) ? uint32_t(bd) : (curPc + uint32_t(bd));
            return Branch(rd, ra, (insn & 1u) != 0, 0, target);
        }
        case 17: MsrChange(insn); return true; // sc
        case 18: {
            const int32_t li = int32_t((insn & 0x03FFFFFCu) << 6) >> 6;
            const uint32_t target = (insn & 2u) ? uint32_t(li) : (curPc + uint32_t(li));
            return Branch(0x14u, 0, (insn & 1u) != 0, 0, target);
        }
        case 19: {
            const uint32_t xo = (insn >> 1) & 1023u;
            if (xo == 16)  return Branch(rd, ra, (insn & 1u) != 0, 1, 0);
            if (xo == 528) return Branch(rd | 4u, ra, (insn & 1u) != 0, 2, 0);
            if (xo == 150) { done = true; break; } // isync
            if (xo == 50)  { MsrChange(insn); return true; } // rfi
            if (xo == 0) { // mcrf
                const uint32_t bf = (insn >> 23) & 7u, bfa = (insn >> 18) & 7u;
                mov(eax, G(kWordCr));
                shr(eax, uint8_t((7u - bfa) * 4u));
                and_(eax, 0xFu);
                SetCrField(bf);
                done = true; break;
            }
            if (xo == 33 || xo == 129 || xo == 193 || xo == 225 || xo == 257 || xo == 289 || xo == 417 || xo == 449) {
                mov(eax, G(kWordCr));
                mov(ecx, eax); shr(ecx, uint8_t(31u - ra)); and_(ecx, 1);
                mov(edx, eax); shr(edx, uint8_t(31u - rb)); and_(edx, 1);
                switch (xo) {
                case 33:  or_(ecx, edx); not_(ecx); break;            // crnor
                case 129: not_(edx); and_(ecx, edx); break;           // crandc
                case 193: xor_(ecx, edx); break;                      // crxor
                case 225: and_(ecx, edx); not_(ecx); break;           // crnand
                case 257: and_(ecx, edx); break;                      // crand
                case 289: xor_(ecx, edx); not_(ecx); break;           // creqv
                case 417: not_(edx); or_(ecx, edx); break;            // crorc
                default:  or_(ecx, edx); break;                       // cror
                }
                and_(ecx, 1);
                shl(ecx, uint8_t(31u - rd));
                and_(eax, ~(1u << (31u - rd)));
                or_(eax, ecx);
                SetGpr(kWordCr, eax);
                done = true; break;
            }
            break;
        }
        case 20: { // rlwimi
            const uint32_t sh = rb, mask = PpcMask((insn >> 6) & 31u, (insn >> 1) & 31u);
            mov(eax, G(rd));
            if (sh) rol(eax, uint8_t(sh));
            if (mask != 0xFFFFFFFFu) {
                and_(eax, mask);
                mov(ecx, A());
                and_(ecx, ~mask);
                or_(eax, ecx);
            }
            SetGpr(ra, eax);
            if (rc) CR0(eax);
            done = true; break;
        }
        case 21: { // rlwinm
            const uint32_t sh = rb, mask = PpcMask((insn >> 6) & 31u, (insn >> 1) & 31u);
            mov(eax, G(rd));
            if (sh) rol(eax, uint8_t(sh));
            if (mask != 0xFFFFFFFFu) and_(eax, mask);
            SetGpr(ra, eax);
            if (rc) CR0(eax);
            done = true; break;
        }
        case 23: { // rlwnm
            const uint32_t mask = PpcMask((insn >> 6) & 31u, (insn >> 1) & 31u);
            mov(eax, G(rd));
            mov(ecx, G(rb));
            rol(eax, cl);
            if (mask != 0xFFFFFFFFu) and_(eax, mask);
            SetGpr(ra, eax);
            if (rc) CR0(eax);
            done = true; break;
        }
        case 24: case 25: case 26: case 27: case 28: case 29: { // ori oris xori xoris andi. andis.
            const uint32_t imm = (op & 1u) ? (uimm << 16) : uimm;
            mov(eax, G(rd));
            if (op <= 25) or_(eax, imm); else if (op <= 27) xor_(eax, imm); else and_(eax, imm);
            SetGpr(ra, eax);
            if (op >= 28) CR0(eax);
            done = true; break;
        }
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
        case 46: MultiWord(insn, rd, ra, simm, true); done = true; break;
        case 47: MultiWord(insn, rd, ra, simm, false); done = true; break;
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
        if (!done) Fallback(insn, IsTimed(insn));
        return false;
    }

    // Branches that stay in the block. A conditional branch forward to one of the block's own
    // instructions jumps to it; one back to the block's first instruction goes round again while the
    // budget lasts. Such a block loads every register it caches at its start (after the budget
    // check), so all of them are loaded on every way to a target; at a target (and at the loop's
    // head) every cached register the block writes counts as dirty (`joinDirty`). The ways in then
    // need no code of their own.
    std::vector<Label*> targets;
    Label* head = nullptr;
    Label* budgetExit = nullptr;
    Cached joinDirty;
    static bool BranchTarget(uint32_t insn, uint32_t pc, uint32_t& target) {
        const uint32_t op = insn >> 26;
        if (op == 16) { const int32_t bd = int32_t(int16_t(insn & 0xFFFCu)); target = (insn & 2u) ? uint32_t(bd) : pc + uint32_t(bd); return true; }
        if (op == 18) { const int32_t li = int32_t((insn & 0x03FFFFFCu) << 6) >> 6; target = (insn & 2u) ? uint32_t(li) : pc + uint32_t(li); return true; }
        return false;
    }

    struct Retry {};
    bool joinAll = false; // joinDirty: every cached register (when Uses() missed a write)
    bool joins = false;   // the block has a loop or a forward branch within it

    uint8_t* Run(uint32_t key, uint8_t*& exitStubOut) {
        align(16);
        uint8_t* entry = const_cast<uint8_t*>(getCurr());
        budgetExit = &NewLabel();
        test(ebp, ebp);
        js(*budgetExit, T_NEAR); // (the entry's first eight bytes: a retired block's are overwritten by a jump)
        sub(ebp, n);
        targets.assign(n, nullptr);
        bool loops = false;
        uint64_t writes = 0;
        uint32_t fwrites = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t target;
            const uint32_t pc = pc0 + i * 4u;
            if (BranchTarget(insns[i], pc, target)) {
                if (target == pc0) loops = joins = true;
                else if (target > pc && target < pc0 + n * 4u && !(target & 3u)) { targets[(target - pc0) / 4u] = &NewLabel(); joins = true; }
            }
            const RegUse u = Uses(insns[i]);
            writes |= u.gw;
            fwrites |= u.fp | u.ff;
        }
        if (joins) {
            for (uint32_t r = 0; r < kWords; r++) if (gSlot[r] >= 0) { mov(GReg(r), gMem[r]); loaded.g |= Bit(r); }
            for (uint32_t r = 0; r < 32; r++) if (fSlot[r] >= 0) { movsd(FReg(r), fMem0[r]); movhpd(FReg(r), fMem1[r]); loaded.f |= 1u << r; }
            joinDirty = joinAll ? loaded : Cached{writes & loaded.g, fwrites & loaded.f};
        }
        if (loops) { head = &NewLabel(); L(*head); dirty = joinDirty; }
        bool ended = false;
        for (idx = 0; idx < n; idx++) {
            curPc = pc0 + idx * 4u;
            if (targets[idx]) { dirty = joinDirty; L(*targets[idx]); }
            Prepare(insns[idx]);
            ended = Insn(insns[idx]);
            loadedAfter[idx] = loaded;
            Seen();
            if (ended) { idx++; break; }
        }
        if (!ended) {
            idx = n - 1u;
            Flush();
            LinkExit(pc0 + n * 4u);
        }
        // A register written that Uses() did not list would not be written back after a join.
        if (joins && ((everDirty.g & ~joinDirty.g) || (everDirty.f & ~joinDirty.f))) throw Retry{};
        // Budget exit: stores the block's pc and leaves without charging it.
        L(*budgetExit);
        exitStubOut = const_cast<uint8_t*>(getCurr());
        mov(eax, pc0);
        jmp(S->exitStorePc, T_NEAR);
        // Links: to blocks that exist, directly; to ones that do not yet, through a stub that looks the
        // target up, until the block is made and the jump patched (S->pending).
        for (const Link& l : links) {
            const uint64_t targetKey = Key64(l.target, key);
            if (l.target == pc0) { PatchRel32(l.field, entry); continue; }
            auto it = S->blocks.find(targetKey);
            if (it != S->blocks.end()) { PatchRel32(l.field, it->second); continue; }
            S->pending.emplace(targetKey, l.field);
            const uint8_t* stub = getCurr();
            mov(eax, l.target);
            jmp(S->dispatch, T_NEAR);
            PatchRel32(l.field, stub);
        }
        // Everything out of line (more may be added while it is emitted).
        for (size_t i = 0; i < late.size(); i++) late[i]();
        return entry;
    }
};

uint8_t* CompileBlock(uint32_t pc, uint32_t n, const uint32_t* insns, bool fpOn, uint32_t key, uint8_t*& exitStub, uint8_t*& end) {
    try {
        for (bool all : {false, true}) {
            try {
                Compiler k(pc, n, insns, fpOn);
                k.joinAll = all;
                uint8_t* entry = k.Run(key, exitStub);
                k.ready(); // resolves the labels
                end = const_cast<uint8_t*>(k.getCurr());
                return entry;
            } catch (const Compiler::Retry&) {
                std::printf("[JIT] block at %08x: a register write the cache's table does not list\n", pc);
            }
        }
        return nullptr;
    } catch (const std::exception& e) {
        std::printf("[JIT] block at %08x not translated: %s\n", pc, e.what());
        return nullptr;
    }
}

} // namespace detail
} // namespace jit
} // namespace espresso
