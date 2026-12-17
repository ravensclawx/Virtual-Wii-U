// Starbuck (ARM926EJ-S) -> AArch64 dynamic recompiler.
//
// Guest r0..r14 live in host registers for the whole time compiled code runs; the guest NZCV flags live
// in w20 (and, when known, in the host flags too: both architectures use the same flag semantics).
// Memory goes through the interpreter's software TLB inline, with out-of-line calls for everything
// else (device registers, misses, unaligned accesses). Blocks are identified by (virtual pc, physical
// page), are linked directly only within a page, and reach other pages through a small lookup table
// that is invalidated whenever the guest flushes its TLB.
#include "debug/debug.h"
#include "cpu/arm926/jit.h"
#include "console/latte/starbuck.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include "cpu/a64_emit.h"

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <memory>
#include <vector>

#pragma clang diagnostic ignored "-Winvalid-offsetof"

namespace console {
namespace armjit {
using namespace cpu;
namespace {

using namespace a64;

constexpr size_t   kCodeSize = 64u << 20;
constexpr size_t   kCodeGuard = 256u << 10;
constexpr uint32_t kMaxBlock = 48;
constexpr uint32_t kFastBits = 14;
constexpr uint64_t kBail = 1ull << 32;

// Host register assignment.
constexpr int CPU = 19, FL = 20, TLB = 21, CYC = 22;
inline int G(uint32_t r) { return r <= 8u ? int(7u + r) : int(14u + r); } // r0-r8: w7-w15, r9-r14: w23-w28

constexpr uint32_t kR      = offsetof(Starbuck, r);
constexpr uint32_t kCpsr   = offsetof(Starbuck, cpsr);
constexpr uint32_t kCycles = offsetof(Starbuck, jitCycles);
constexpr uint32_t kGen    = offsetof(Starbuck, jitGen);
constexpr uint32_t kLink   = offsetof(Starbuck, jitLinkSite);
constexpr uint64_t kTlb    = offsetof(Starbuck, tlb_);
static_assert(kR + 64u < 252u && kCpsr < 4096u && kCycles < 4096u && kGen < 4096u && kLink < 4096u);
static_assert((kLink & 7u) == 0 && (kR & 3u) == 0);
static_assert(sizeof(Starbuck::TlbEntry) == 32 && offsetof(Starbuck::TlbEntry, jitTag) == 16 &&
              offsetof(Starbuck::TlbEntry, jitAddend) == 24 &&
              offsetof(Starbuck::TlbEntry, ppage) == 4 && offsetof(Starbuck::TlbEntry, codeTag) == 20 && Starbuck::TLB_SIZE == 4096);

struct Asm : Emitter {
    void ands(int rd, int rn, int rm) { w(0x6A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void adc(int rd, int rn, int rm)  { w(0x1A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void sbc(int rd, int rn, int rm)  { w(0x5A000000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lslv(int rd, int rn, int rm) { w(0x1AC02000u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void lsrv(int rd, int rn, int rm) { w(0x1AC02400u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void asrv(int rd, int rn, int rm) { w(0x1AC02800u | uint32_t(rm) << 16 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void madd(int rd, int rn, int rm, int ra) { w(0x1B000000u | uint32_t(rm) << 16 | uint32_t(ra) << 10 | uint32_t(rn) << 5 | uint32_t(rd)); }
    void mrs_nzcv(int rt) { w(0xD53B4200u | uint32_t(rt)); }
    void msr_nzcv(int rt) { w(0xD51B4200u | uint32_t(rt)); }
    void adr(int rd, const uint32_t* target) {
        uint32_t d = uint32_t((target - p) * 4);
        w(0x10000000u | (d & 3u) << 29 | ((d >> 2) & 0x7FFFFu) << 5 | uint32_t(rd));
    }
    void stpw(int rt, int rt2, int rn, int32_t off) { w(0x29000000u | (uint32_t(off / 4) & 0x7Fu) << 15 | uint32_t(rt2) << 10 | uint32_t(rn) << 5 | uint32_t(rt)); }
    void tbnz32(int rt, ptrdiff_t off = 0) { w(0xB7000000u | (uint32_t(off) & 0x3FFFu) << 5 | uint32_t(rt)); } // tbnz xt, #32
};

struct FastEntry {
    uint32_t pc;
    uint32_t ppage; // the physical page the block was translated from
    const uint32_t* code;
};
static_assert(sizeof(FastEntry) == 16);

struct Block {
    const uint32_t* code;
    uint32_t srcOff; // index into State::src
    uint32_t n;
};

enum Thunk { T_R8, T_R16, T_R32, T_W8, T_W16, T_W32, T_INTERP, T_INTERP_END, T_MSR, T_NUM };

struct State {
    bool ok = false;
    bool stats = false;
    uint32_t* base = nullptr;
    uint32_t* cur = nullptr;
    uint32_t* start = nullptr; // first block (after the trampolines)
    uint32_t* limit = nullptr;
    FastEntry* fast = nullptr;
    // Beside each lookup-table entry: what its block was translated from, so that an entry left behind
    // by a mapping change (new generation) can be confirmed without the hash lookup.
    // Per physical page with translated code: its blocks, and a copy of the page in which the bytes
    // of every block are as that block was translated. A page that still equals the copy needs no
    // block-by-block comparison.
    struct PageBlock { uint32_t off, srcOff, n; bool thumb; };
    struct CodePage { std::vector<PageBlock> blocks; std::unique_ptr<uint8_t[]> snap; };
    std::unordered_map<uint32_t, CodePage> pages;
    uint64_t pageChecks = 0, pageSlowChecks = 0;
    std::unordered_map<uint64_t, Block> blocks;
    std::vector<uint32_t> src;
    void (*enter)(Starbuck*, const uint32_t*) = nullptr;
    uint32_t* loadState = nullptr;
    uint32_t* storeState = nullptr;
    uint32_t* exitNoStore = nullptr;
    uint32_t* exitCommon = nullptr;
    uint32_t* exitPc = nullptr;
    uint32_t* exitLink = nullptr;
    uint32_t* exitInterwork = nullptr;
    uint32_t* exitArm = nullptr;
    uint32_t* exitThumb = nullptr;   // w0 = Thumb-state target (even)
    uint32_t* exitThumbBx = nullptr; // leaving Thumb code: w0 = target, bit 0 selects the state
    uint32_t* thunk[T_NUM] = {};
    // statistics
    uint64_t compiled = 0, flushes = 0, compileTicks = 0, insns = 0, runs = 0, links = 0, lookups = 0;
    uint64_t interpCalls = 0, stepFallbacks = 0, thumbInsns = 0;
    std::vector<uint64_t> fbHist, fbThumb;
    // why a run of translated code ended (statistics only)
    enum { W_NONE, W_INTERP_END, W_MSR, W_INTERP_BAIL, W_IO, W_LINK, W_BUDGET, W_MISS, W_NUM };
    uint32_t why = W_NONE;
    uint64_t whyCount[W_NUM] = {}, whyInsns[W_NUM] = {};
    std::vector<uint64_t> endHist;
    std::unordered_map<uint32_t, uint64_t> missPc;
};
State* S = nullptr;

// ---------------------------------------------------------------- helpers called from compiled code

uint64_t HRead8(Starbuck* c, uint32_t addr, uint32_t, uint32_t pc) {
    uint32_t v = c->MemRead8(addr);
    if (c->JitDataAbort(pc)) { S->why = State::W_IO; return kBail; }
    return v;
}
uint64_t HRead16(Starbuck* c, uint32_t addr, uint32_t, uint32_t pc) {
    uint32_t v = c->MemRead16(addr);
    if (c->JitDataAbort(pc)) { S->why = State::W_IO; return kBail; }
    return v;
}
uint64_t HRead32(Starbuck* c, uint32_t addr, uint32_t, uint32_t pc) {
    uint32_t v = c->MemRead32(addr);
    if (c->JitDataAbort(pc)) { S->why = State::W_IO; return kBail; }
    return v;
}
uint64_t HWrite8(Starbuck* c, uint32_t addr, uint32_t val, uint32_t pc) {
    c->MemWrite8(addr, uint8_t(val));
    if (c->JitDataAbort(pc)) { S->why = State::W_IO; return kBail; }
    c->JitAfterIo();
    return 0;
}
uint64_t HWrite16(Starbuck* c, uint32_t addr, uint32_t val, uint32_t pc) {
    c->MemWrite16(addr, uint16_t(val));
    if (c->JitDataAbort(pc)) { S->why = State::W_IO; return kBail; }
    c->JitAfterIo();
    return 0;
}
uint64_t HWrite32(Starbuck* c, uint32_t addr, uint32_t val, uint32_t pc) {
    c->MemWrite32(addr, val);
    if (c->JitDataAbort(pc)) { S->why = State::W_IO; return kBail; }
    c->JitAfterIo();
    return 0;
}
uint64_t HInterp(Starbuck* c, uint32_t ins, uint32_t pc, uint32_t) {
    if (__builtin_expect(S->stats, 0)) { S->interpCalls++; if (c->cpsr & 0x20u) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++; }
    if (c->JitInterpret(ins, pc)) { S->why = State::W_INTERP_BAIL; return kBail; }
    return 0;
}
uint64_t HInterpEnd(Starbuck* c, uint32_t ins, uint32_t pc, uint32_t) {
    if (__builtin_expect(S->stats, 0)) { S->interpCalls++; if (c->cpsr & 0x20u) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++; }
    if (__builtin_expect(S->stats, 0)) { S->why = State::W_INTERP_END; S->endHist[(c->cpsr & 0x20u) ? 0x100u : (ins >> 20) & 0xFFu]++; }
    c->JitInterpret(ins, pc);
    return kBail;
}

// MSR: IOSU masks and unmasks interrupts around every critical section. As long as the processor mode
// stays the same the translated code can go on with the next block; an interrupt that the write
// unmasked is taken there, because JitAfterIo() ends the time slice when one is pending.
uint64_t HMsr(Starbuck* c, uint32_t ins, uint32_t pc, uint32_t) {
    if (__builtin_expect(S->stats, 0)) { S->interpCalls++; if (c->cpsr & 0x20u) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++; }
    const uint32_t before = c->cpsr;
    if (c->JitInterpret(ins, pc)) { S->why = State::W_MSR; return kBail; }
    if ((c->cpsr ^ before) & 0x3Fu) { S->why = State::W_MSR; return kBail; } // mode (banked registers, access rights) or Thumb state changed
    c->JitAfterIo();
    return 0;
}

// ---------------------------------------------------------------- trampolines

void EmitTrampolines() {
    Asm e;
    e.p = S->base;

    S->loadState = e.p;
    for (uint32_t i = 0; i < 14; i += 2) e.ldpw(G(i), G(i + 1), CPU, int32_t(kR + 4 * i));
    e.ldr(G(14), CPU, kR + 56);
    e.ldr(FL, CPU, kCpsr);
    e.andImm(FL, FL, 0xF0000000u);
    e.ret();

    S->storeState = e.p;
    for (uint32_t i = 0; i < 14; i += 2) e.stpw(G(i), G(i + 1), CPU, int32_t(kR + 4 * i));
    e.str(G(14), CPU, kR + 56);
    e.ldr(16, CPU, kCpsr);
    e.andImm(16, 16, 0x0FFFFFFFu);
    e.orr(16, 16, FL);
    e.str(16, CPU, kCpsr);
    e.ret();

    S->exitNoStore = e.p;
    e.ldp(19, 20, SP, 16);
    e.ldp(21, 22, SP, 32);
    e.ldp(23, 24, SP, 48);
    e.ldp(25, 26, SP, 64);
    e.ldp(27, 28, SP, 80);
    e.ldp_post(29, 30, SP, 96);
    e.ret();

    S->exitCommon = e.p;
    e.blto(S->storeState);
    e.str(CYC, CPU, kCycles);
    e.bto(S->exitNoStore);

    S->exitPc = e.p; // w0 = next guest pc
    e.str(0, CPU, kR + 60);
    e.bto(S->exitCommon);

    S->exitLink = e.p; // w0 = next guest pc, x1 = branch site to link
    e.str(0, CPU, kR + 60);
    e.strx(1, CPU, kLink);
    e.bto(S->exitCommon);

    S->exitInterwork = e.p; // w0 = branch target, bit 0 selects Thumb
    uint32_t* toThumb = e.p;
    e.tbnz(0, 0);
    S->exitArm = e.p;       // w0 = ARM-state target
    e.andImm(0, 0, 0xFFFFFFFCu);
    e.str(0, CPU, kR + 60);
    e.ubfx(1, 0, 2, kFastBits);
    e.movi64(2, uint64_t(reinterpret_cast<uintptr_t>(S->fast)));
    e.addx(2, 2, 1, 4);
    e.ldr(3, 2, 0);
    e.ldr(4, 2, 4);
    // The entry counts while the TLB maps the target's page to the page the block came from and the
    // page's blocks have been confirmed since that TLB entry was filled (codeTag).
    e.ubfx(5, 0, 12, 12);
    e.addx(5, TLB, 5, 5);
    e.ldr(6, 5, 20);
    e.ldr(5, 5, 4);
    e.eor(3, 3, 0);
    e.eor(4, 4, 5);
    e.orr(3, 3, 4);
    e.andImm(1, 0, 0xFFFFF000u);
    e.eor(6, 6, 1);
    e.orr(3, 3, 6);
    e.cbnz(3, S->exitCommon - e.p);
    e.ldrx(3, 2, 8);
    e.br(3);
    Patch14(toThumb, e.p);
    e.andImm(0, 0, 0xFFFFFFFEu);
    e.ldr(1, CPU, kCpsr);
    e.orrImm(1, 1, 0x20u);
    e.str(1, CPU, kCpsr);
    S->exitThumb = e.p;     // w0 = Thumb-state target (even): the same table, tagged with bit 0
    e.str(0, CPU, kR + 60);
    e.ubfx(1, 0, 1, kFastBits);
    e.movi64(2, uint64_t(reinterpret_cast<uintptr_t>(S->fast)));
    e.addx(2, 2, 1, 4);
    e.ldr(3, 2, 0);
    e.ldr(4, 2, 4);
    e.ubfx(5, 0, 12, 12);
    e.addx(5, TLB, 5, 5);
    e.ldr(6, 5, 20);
    e.ldr(5, 5, 4);
    e.orrImm(16, 0, 1u);
    e.eor(3, 3, 16);
    e.eor(4, 4, 5);
    e.orr(3, 3, 4);
    e.andImm(1, 0, 0xFFFFF000u);
    e.eor(6, 6, 1);
    e.orr(3, 3, 6);
    e.cbnz(3, S->exitCommon - e.p);
    e.ldrx(3, 2, 8);
    e.br(3);

    S->exitThumbBx = e.p;
    {
        uint32_t* stay = e.p;
        e.tbnz(0, 0);
        e.ldr(1, CPU, kCpsr);
        e.andImm(1, 1, 0xFFFFFFDFu);
        e.str(1, CPU, kCpsr);
        e.bto(S->exitArm);
        Patch14(stay, e.p);
        e.andImm(0, 0, 0xFFFFFFFEu);
        e.bto(S->exitThumb);
    }

    S->enter = reinterpret_cast<void (*)(Starbuck*, const uint32_t*)>(e.p);
    e.stp_pre(29, 30, SP, -96);
    e.addix(29, SP, 0);
    e.stp(19, 20, SP, 16);
    e.stp(21, 22, SP, 32);
    e.stp(23, 24, SP, 48);
    e.stp(25, 26, SP, 64);
    e.stp(27, 28, SP, 80);
    e.movx(CPU, 0);
    e.movi64(TLB, kTlb);
    e.addx(TLB, CPU, TLB);
    e.ldr(CYC, CPU, kCycles);
    e.blto(S->loadState);
    e.br(1);

    using Helper = uint64_t (*)(Starbuck*, uint32_t, uint32_t, uint32_t);
    static const Helper helpers[T_NUM] = { HRead8, HRead16, HRead32, HWrite8, HWrite16, HWrite32, HInterp, HInterpEnd, HMsr };
    for (int t = 0; t < T_NUM; t++) {
        S->thunk[t] = e.p;
        e.stp_pre(29, 30, SP, -16);
        e.blto(S->storeState);
        e.str(CYC, CPU, kCycles);
        e.movx(0, CPU);
        e.movi64(16, uint64_t(reinterpret_cast<uintptr_t>(helpers[t])));
        e.blr(16);
        uint32_t* bail = e.p;
        e.tbnz32(0);
        e.blto(S->loadState);
        e.ldr(CYC, CPU, kCycles);
        e.msr_nzcv(FL);
        e.ldp_post(29, 30, SP, 16);
        e.ret();
        Patch14(bail, e.p);
        e.addix(SP, SP, 16);
        e.bto(S->exitNoStore);
    }
    S->cur = S->start = e.p;
}

// ---------------------------------------------------------------- compiler

inline uint32_t Ror32(uint32_t v, uint32_t s) { s &= 31u; return s ? ((v >> s) | (v << (32u - s))) : v; }

enum { HF_NONE = 0, HF_NZ = 1, HF_NZCV = 2 };

struct Compiler {
    Asm e;
    bool thumb = false;
    uint32_t idlePc = 0;
    uint32_t blockPc = 0;
    uint32_t blHiPc = ~0u, blHiVal = 0; // the first half of a Thumb BL translated last, and the lr it sets
    uint32_t n = 0;
    int hf = HF_NONE; // which guest flags the host flags currently mirror

    enum { SL_READ, SL_WRITE, SL_INTERP };
    struct Slow { uint32_t* site; uint32_t* back; uint8_t kind, size; int8_t reg; uint32_t pc, ins; bool end = false; };
    struct Stub { uint32_t* site; uint32_t target; };
    struct RemFix { uint32_t* at; uint32_t idx; };
    std::vector<Slow> slows;
    std::vector<Stub> stubs;
    std::vector<RemFix> rems;

    // Gives back the cycles of the instructions after `idx` when leaving the block early.
    void Rem(uint32_t idx) { rems.push_back({ e.p, idx }); e.addi(CYC, CYC, 0); }

    void EnsureFlags(uint32_t cond) {
        int need = (cond <= 1u || cond == 4u || cond == 5u) ? HF_NZ : HF_NZCV;
        if (hf < need) { e.msr_nzcv(FL); hf = HF_NZCV; }
    }
    uint32_t* CondBegin(uint32_t cond) {
        if (cond == 0xEu) return nullptr;
        EnsureFlags(cond);
        uint32_t* site = e.p;
        e.bcond(Invert(Cond(cond)));
        return site;
    }
    void CondEnd(uint32_t* site, int hfBefore, bool bodyLeaves) {
        if (!site) return;
        Patch19(site, e.p);
        hf = bodyLeaves ? hfBefore : (hf < hfBefore ? hf : hfBefore);
    }

    void Interp(uint32_t ins, uint32_t pc, bool end) {
        e.movi(1, ins);
        e.movi(2, pc);
        e.blto(S->thunk[end ? T_INTERP_END : T_INTERP]);
        hf = HF_NZCV;
    }

    void ExitDirect(uint32_t target) {
        if ((target >> 12) == (blockPc >> 12) && (idlePc == 0 || target != idlePc)) {
            stubs.push_back({ e.p, target });
            e.b();
        } else {
            e.movi(0, target);
            e.bto(thumb ? S->exitThumb : S->exitArm);
        }
    }

    // Address in w0. Leaves the zero-extended value in `dst`.
    void Load(uint32_t size, int dst, uint32_t pc) {
        e.ubfx(1, 0, 12, 12);
        e.addx(1, TLB, 1, 5);
        e.ldr(2, 1, 16);
        e.andImm(3, 0, 0xFFFFF000u | (size - 1u));
        e.ldrx(4, 1, 24);
        e.eor(2, 2, 3);
        uint32_t* site = e.p;
        e.cbnz(2);
        if (size == 4)      { e.ldr_x(dst, 4, 0);  e.rev(dst, dst); }
        else if (size == 2) { e.ldrh_x(dst, 4, 0); e.rev16(dst, dst); }
        else                { e.ldrb_x(dst, 4, 0); }
        slows.push_back({ site, e.p, SL_READ, uint8_t(size), int8_t(dst), pc, 0 });
    }
    // Address in w0, value in `src` (a guest register's host register, or w6).
    void Store(uint32_t size, int src, uint32_t pc) {
        e.ubfx(1, 0, 12, 12);
        e.addx(1, TLB, 1, 5);
        e.ldr(2, 1, 16);
        e.andImm(3, 0, 0xFFFFF000u | (size - 1u));
        e.ldrx(4, 1, 24);
        e.eor(2, 2, 3);
        uint32_t* site = e.p;
        e.cbnz(2);
        if (size == 4)      { e.rev(5, src);   e.str_x(5, 4, 0); }
        else if (size == 2) { e.rev16(5, src); e.strh_x(5, 4, 0); }
        else                { e.strb_x(src, 4, 0); }
        slows.push_back({ site, e.p, SL_WRITE, uint8_t(size), int8_t(src), pc, 0 });
    }

    // ---- data processing ----
    bool DataProc(uint32_t ins, uint32_t pc, uint32_t idx) {
        const uint32_t cond = ins >> 28;
        const bool I = (ins >> 25) & 1u;
        const uint32_t op = (ins >> 21) & 15u;
        const bool Sf = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, rm = ins & 15u;
        const bool test = op >= 8u && op <= 11u;
        const bool logical = op < 2u || op == 8u || op == 9u || op >= 12u;
        const bool regShift = !I && (ins & 0x10u);
        const bool usesRn = op != 13u && op != 15u;
        const bool toPc = rd == 15u && !test;

        if (test && !Sf) { Interp(ins, pc, false); return false; }
        if (toPc && Sf) { Interp(ins, pc, true); return true; } // exception return
        if (regShift && (((ins >> 8) & 15u) == 15u || rm == 15u || (usesRn && rn == 15u) || toPc || (Sf && logical))) {
            Interp(ins, pc, toPc);
            return toPc;
        }

        uint32_t* site = CondBegin(cond);
        const int hfBefore = hf;

        // operand 2
        int m = -1;
        bool mImm = false;
        uint32_t imm = 0;
        int cReg = -1, cConst = -1;
        const bool wantC = Sf && logical;
        if (I) {
            uint32_t rot = ((ins >> 8) & 15u) * 2u;
            imm = Ror32(ins & 0xFFu, rot);
            mImm = true;
            if (wantC && rot) cConst = int(imm >> 31);
        } else if (!regShift) {
            const uint32_t type = (ins >> 5) & 3u, amt = (ins >> 7) & 31u;
            int v;
            if (rm == 15u) { e.movi(1, pc + 8); v = 1; } else v = G(rm);
            if (amt == 0) {
                switch (type) {
                case 0: m = v; break;
                case 1: if (wantC) { e.lsr(17, v, 31); cReg = 17; } mImm = true; imm = 0; break;
                case 2: if (wantC) { e.lsr(17, v, 31); cReg = 17; } e.asr(1, v, 31); m = 1; break;
                default: // RRX
                    if (wantC) { e.andImm(17, v, 1); cReg = 17; }
                    e.lsr(2, v, 1);
                    e.ubfx(16, FL, 29, 1);
                    e.orr(1, 2, 16, 31);
                    m = 1;
                    break;
                }
            } else {
                switch (type) {
                case 0: if (wantC) { e.ubfx(17, v, 32u - amt, 1); cReg = 17; } e.lsl(1, v, amt); break;
                case 1: if (wantC) { e.ubfx(17, v, amt - 1u, 1); cReg = 17; } e.lsr(1, v, amt); break;
                case 2: if (wantC) { e.ubfx(17, v, amt - 1u, 1); cReg = 17; } e.asr(1, v, amt); break;
                default: if (wantC) { e.ubfx(17, v, amt - 1u, 1); cReg = 17; } e.w(0x13800000u | uint32_t(v) << 16 | amt << 10 | uint32_t(v) << 5 | 1u); break;
                }
                m = 1;
            }
        } else {
            const uint32_t type = (ins >> 5) & 3u;
            const int v = G(rm), s = G((ins >> 8) & 15u);
            e.andImm(16, s, 0xFFu);
            switch (type) {
            case 0: e.lslv(1, v, 16); e.cmpi(16, 31); e.csel(1, 1, ZR, LS); hf = HF_NONE; break;
            case 1: e.lsrv(1, v, 16); e.cmpi(16, 31); e.csel(1, 1, ZR, LS); hf = HF_NONE; break;
            case 2: e.movz(17, 31); e.cmpi(16, 31); e.csel(16, 16, 17, LS); e.asrv(1, v, 16); hf = HF_NONE; break;
            default: e.rorv(1, v, 16); break;
            }
            m = 1;
        }
        if ((op == 5u || op == 6u || op == 7u) && hf < HF_NZCV) { e.msr_nzcv(FL); hf = HF_NZCV; }

        int a = ZR;
        if (usesRn) {
            if (rn == 15u) { e.movi(2, pc + 8); a = 2; } else a = G(rn);
        }
        const int d = test ? ZR : (rd == 15u ? 0 : G(rd));
        auto M = [&]() -> int {
            if (!mImm) return m;
            if (imm == 0) return ZR;
            e.movi(1, imm);
            return 1;
        };
        int res = d; // register holding the result, for the flag update of logical operations
        bool nzDone = false;
        switch (op) {
        case 0x0: if (Sf) { e.ands(d, a, M()); nzDone = true; } else if (mImm) e.andImm(d, a, imm); else e.and_(d, a, m); break;
        case 0x1: if (mImm) e.eorImm(d, a, imm); else e.eor(d, a, m); break;
        case 0x2:
            if (Sf) { if (mImm && imm < 4096u) e.subsi(d, a, imm); else e.subs(d, a, M()); }
            else if (mImm) e.addImm(d, a, int32_t(0u - imm)); else e.sub(d, a, m);
            break;
        case 0x3: { int mm = M(); if (Sf) e.subs(d, mm, a); else e.sub(d, mm, a); break; }
        case 0x4:
            if (Sf) { if (mImm && imm < 4096u) e.addsi(d, a, imm); else e.adds(d, a, M()); }
            else if (mImm) e.addImm(d, a, int32_t(imm)); else e.add(d, a, m);
            break;
        case 0x5: { int mm = M(); if (Sf) e.adcs(d, a, mm); else e.adc(d, a, mm); break; }
        case 0x6: { int mm = M(); if (Sf) e.sbcs(d, a, mm); else e.sbc(d, a, mm); break; }
        case 0x7: { int mm = M(); if (Sf) e.sbcs(d, mm, a); else e.sbc(d, mm, a); break; }
        case 0x8: e.ands(ZR, a, M()); nzDone = true; break;
        case 0x9: e.eor(0, a, M()); res = 0; break;
        case 0xA: if (mImm && imm < 4096u) e.subsi(ZR, a, imm); else e.subs(ZR, a, M()); break;
        case 0xB: if (mImm && imm < 4096u) e.addsi(ZR, a, imm); else e.adds(ZR, a, M()); break;
        case 0xC: if (mImm) e.orrImm(d, a, imm); else e.orr(d, a, m); break;
        case 0xD: if (mImm) e.movi(d, imm); else if (d != m) e.mov(d, m); break;
        case 0xE: if (mImm) e.andImm(d, a, ~imm); else e.bic(d, a, m); break;
        default:  if (mImm) e.movi(d, ~imm); else e.mvn(d, m); break;
        }
        if (Sf) {
            if (!logical) {
                e.mrs_nzcv(FL);
                hf = HF_NZCV;
            } else {
                if (!nzDone) e.ands(ZR, res, res);
                e.mrs_nzcv(16);
                e.andImm(FL, FL, 0x30000000u);
                e.orr(FL, FL, 16);
                if (cReg >= 0) e.bfi(FL, cReg, 29, 1);
                else if (cConst == 1) e.orrImm(FL, FL, 0x20000000u);
                else if (cConst == 0) e.andImm(FL, FL, 0xDFFFFFFFu);
                hf = HF_NZ;
            }
        }
        if (toPc) {
            Rem(idx);
            e.bto(S->exitArm);
        }
        CondEnd(site, hfBefore, toPc);
        return toPc && cond == 0xEu;
    }

    // ---- LDR / STR / LDRB / STRB ----
    bool LoadStore(uint32_t ins, uint32_t pc, uint32_t idx) {
        const uint32_t cond = ins >> 28;
        const bool I = (ins >> 25) & 1u, P = (ins >> 24) & 1u, U = (ins >> 23) & 1u, B = (ins >> 22) & 1u;
        const bool W = (ins >> 21) & 1u, L = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, rm = ins & 15u;
        const uint32_t st = (ins >> 5) & 3u, amt = (ins >> 7) & 31u;
        const bool wbAny = !P || W;
        if ((I && (rm == 15u || (amt == 0 && st == 3u))) || (!L && rd == 15u) || (rn == 15u && wbAny)) {
            Interp(ins, pc, false);
            return false;
        }
        uint32_t* site = CondBegin(cond);
        const int hfBefore = hf;
        const uint32_t imm12 = ins & 0xFFFu;

        // Offset register (for I): returns the host register holding the offset, shifted when needed.
        auto offReg = [&]() -> int {
            if (amt == 0) {
                if (st == 0) return G(rm);
                if (st == 1) { e.movz(6, 0); return 6; }
                e.asr(6, G(rm), 31);
                return 6;
            }
            if (st == 0) e.lsl(6, G(rm), amt);
            else if (st == 1) e.lsr(6, G(rm), amt);
            else if (st == 2) e.asr(6, G(rm), amt);
            else e.w(0x13800000u | uint32_t(G(rm)) << 16 | amt << 10 | uint32_t(G(rm)) << 5 | 6u);
            return 6;
        };
        auto applyOff = [&](int dst, int base) { // dst = base +- offset
            if (!I) { e.addImm(dst, base, U ? int32_t(imm12) : -int32_t(imm12)); return; }
            if (st == 0 && amt != 0) { if (U) e.add(dst, base, G(rm), amt); else e.sub(dst, base, G(rm), amt); return; }
            int o = offReg();
            if (U) e.add(dst, base, o); else e.sub(dst, base, o);
        };

        if (rn == 15u) {
            if (!I) e.movi(0, U ? pc + 8 + imm12 : pc + 8 - imm12);
            else { e.movi(2, pc + 8); applyOff(0, 2); }
        } else if (!P) {
            e.mov(0, G(rn));
        } else {
            applyOff(0, G(rn));
        }

        bool leaves = false;
        if (L) {
            const bool wb = wbAny && rd != rn;
            const int dst = (rd == 15u) ? 0 : (wb ? 5 : G(rd));
            Load(B ? 1 : 4, dst, pc);
            if (wb) applyOff(G(rn), G(rn));
            if (rd == 15u) {
                Rem(idx);
                e.bto(S->exitInterwork);
                leaves = true;
            } else if (wb) {
                e.mov(G(rd), 5);
            }
        } else {
            Store(B ? 1 : 4, G(rd), pc);
            if (wbAny) applyOff(G(rn), G(rn));
        }
        CondEnd(site, hfBefore, leaves);
        return leaves && cond == 0xEu;
    }

    // ---- LDRH / STRH / LDRSB / LDRSH ----
    bool HalfStore(uint32_t ins, uint32_t pc) {
        const uint32_t cond = ins >> 28;
        const bool P = (ins >> 24) & 1u, U = (ins >> 23) & 1u, I = (ins >> 22) & 1u, W = (ins >> 21) & 1u, L = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, sh = (ins >> 5) & 3u, rm = ins & 15u;
        if ((!L && sh != 1u) || rn == 15u || rd == 15u || (!I && rm == 15u)) { Interp(ins, pc, false); return false; }
        uint32_t* site = CondBegin(cond);
        const int hfBefore = hf;
        const uint32_t imm8 = ((ins >> 4) & 0xF0u) | (ins & 0xFu);
        auto applyOff = [&](int dst, int base) {
            if (I) e.addImm(dst, base, U ? int32_t(imm8) : -int32_t(imm8));
            else if (U) e.add(dst, base, G(rm));
            else e.sub(dst, base, G(rm));
        };
        if (P) applyOff(0, G(rn)); else e.mov(0, G(rn));
        const bool wbAny = !P || W;
        if (L) {
            const bool wb = wbAny && rd != rn;
            const int dst = wb ? 5 : G(rd);
            Load(sh == 2u ? 1 : 2, dst, pc);
            if (sh == 2u) e.sxtb(dst, dst);
            else if (sh == 3u) e.sxth(dst, dst);
            if (wb) { applyOff(G(rn), G(rn)); e.mov(G(rd), 5); }
        } else {
            Store(2, G(rd), pc);
            if (wbAny) applyOff(G(rn), G(rn));
        }
        CondEnd(site, hfBefore, false);
        return false;
    }

    // ---- LDM / STM ----
    bool BlockXfer(uint32_t ins, uint32_t pc, uint32_t idx) {
        const uint32_t cond = ins >> 28;
        const bool P = (ins >> 24) & 1u, U = (ins >> 23) & 1u, Sb = (ins >> 22) & 1u, W = (ins >> 21) & 1u, L = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, list = ins & 0xFFFFu;
        const uint32_t count = uint32_t(__builtin_popcount(list));
        const bool hasPc = (list >> 15) & 1u;
        // A store that writes back a base which is in the list but not first stores the updated base: left to
        // the interpreter.
        const bool baseStoredLate = !L && W && (list & (1u << rn)) && (list & ((1u << rn) - 1u));
        if (Sb || rn == 15u || count == 0 || (!L && hasPc) || baseStoredLate) {
            bool end = Sb && L && hasPc; // exception return
            Interp(ins, pc, end);
            return end;
        }
        uint32_t* site = CondBegin(cond);
        const int hfBefore = hf;
        const int32_t startOff = U ? (P ? 4 : 0) : (P ? -int32_t(4u * count) : -int32_t(4u * count) + 4);
        e.addImm(0, G(rn), startOff);
        e.ubfx(1, 0, 12, 12);
        e.addx(1, TLB, 1, 5);
        e.ldr(2, 1, 16);
        e.andImm(3, 0, 0xFFFFF003u);
        e.ldrx(4, 1, 24);
        e.eor(2, 2, 3);
        if (count > 1u) { // every word must be in the same page
            e.andImm(3, 0, 0xFFFu);
            e.addi(3, 3, 4u * count - 4u);
            e.lsr(3, 3, 12);
            e.orr(2, 2, 3);
        }
        uint32_t* slowSite = e.p;
        e.cbnz(2);
        e.addx_uxtw(4, 4, 0);
        uint32_t k = 0;
        for (uint32_t i = 0; i < 16; i++) {
            if (!((list >> i) & 1u)) continue;
            if (L) { e.ldr(16, 4, 4u * k); e.rev(i == 15u ? 0 : G(i), 16); }
            else   { e.rev(16, G(i)); e.str(16, 4, 4u * k); }
            k++;
        }
        const bool wb = W && !(L && ((list >> rn) & 1u));
        if (wb) e.addImm(G(rn), G(rn), U ? int32_t(4u * count) : -int32_t(4u * count));
        const bool leaves = L && hasPc;
        if (leaves) {
            if (thumb) e.bto(S->exitThumbBx); // Thumb blocks count their budget per instruction
            else { Rem(idx); e.bto(S->exitInterwork); }
        }
        // A pop into pc must not come back: the fast path has no code after its exit branch.
        slows.push_back({ slowSite, e.p, SL_INTERP, 0, 0, pc, ins, leaves });
        CondEnd(site, hfBefore, leaves);
        return leaves && cond == 0xEu;
    }

    // Returns true when the block ends after this instruction.
    bool Insn(uint32_t ins, uint32_t pc, uint32_t idx) {
        const uint32_t cond = ins >> 28;
        if (cond == 0xFu) {
            if ((ins & 0x0E000000u) == 0x0A000000u) { // BLX <imm>: call into Thumb code
                int32_t off = int32_t((ins & 0x00FFFFFFu) << 8) >> 6;
                off |= int32_t(((ins >> 24) & 1u) << 1);
                e.movi(G(14), pc + 4);
                e.movi(0, (pc + 8 + uint32_t(off)) | 1u);
                Rem(idx);
                e.bto(S->exitInterwork);
                return true;
            }
            if ((ins & 0x0D70F000u) == 0x0550F000u) return false; // PLD
            Interp(ins, pc, true);
            return true;
        }
        if ((ins & 0x0FFFFFF0u) == 0x012FFF10u || (ins & 0x0FFFFFF0u) == 0x012FFF30u) { // BX / BLX Rm
            const uint32_t rm = ins & 15u;
            const bool link = (ins & 0x20u) != 0;
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            if (rm == 15u) e.movi(0, pc + 8); else e.mov(0, G(rm));
            if (link) e.movi(G(14), pc + 4);
            Rem(idx);
            e.bto(S->exitInterwork);
            CondEnd(site, hfBefore, true);
            return cond == 0xEu;
        }
        if ((ins & 0x0FFF0FF0u) == 0x016F0F10u) { // CLZ
            const uint32_t rm = ins & 15u, rd = (ins >> 12) & 15u;
            if (rm == 15u || rd == 15u) { Interp(ins, pc, false); return false; }
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            e.clz(G(rd), G(rm));
            CondEnd(site, hfBefore, false);
            return false;
        }
        if ((ins & 0x0E000000u) == 0x0A000000u) { // B / BL
            const uint32_t target = pc + 8 + uint32_t(int32_t((ins & 0x00FFFFFFu) << 8) >> 6);
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            if (ins & (1u << 24)) e.movi(G(14), pc + 4);
            Rem(idx);
            ExitDirect(target);
            CondEnd(site, hfBefore, true);
            return cond == 0xEu;
        }
        if ((ins & 0x0F000000u) == 0x0F000000u) { Interp(ins, pc, true); return true; } // SWI
        if ((ins & 0x0F000010u) == 0x0E000010u) { // MRC / MCR
            const uint32_t cp = (ins >> 8) & 15u, crn = (ins >> 16) & 15u, crm = ins & 15u, op2 = (ins >> 5) & 7u;
            const bool load = (ins >> 20) & 1u;
            if (cp != 15u) return false; // other coprocessors: ignored by the interpreter too
            if (load) { Interp(ins, pc, false); return false; }
            // Data-cache and write-buffer maintenance does nothing here; IOSU runs it in long loops.
            if (crn == 7u && !(crm == 0u && op2 == 4u) && crm != 5u && crm != 7u) return false;
            Interp(ins, pc, true);
            return true;
        }
        if ((ins & 0x0FB00FF0u) == 0x01000090u) { Interp(ins, pc, false); return false; } // SWP
        if ((ins & 0x0FC000F0u) == 0x00000090u) { // MUL / MLA
            const uint32_t rd = (ins >> 16) & 15u, rn = (ins >> 12) & 15u, rs = (ins >> 8) & 15u, rm = ins & 15u;
            const bool acc = (ins >> 21) & 1u;
            if ((ins & (1u << 20)) || rd == 15u || rs == 15u || rm == 15u || (acc && rn == 15u)) { Interp(ins, pc, false); return false; }
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            if (acc) e.madd(G(rd), G(rm), G(rs), G(rn)); else e.mul(G(rd), G(rm), G(rs));
            CondEnd(site, hfBefore, false);
            return false;
        }
        if ((ins & 0x0F8000F0u) == 0x00800090u) { // UMULL / UMLAL / SMULL / SMLAL
            const uint32_t hi = (ins >> 16) & 15u, lo = (ins >> 12) & 15u, rs = (ins >> 8) & 15u, rm = ins & 15u;
            const bool sign = (ins >> 22) & 1u, acc = (ins >> 21) & 1u;
            if ((ins & (1u << 20)) || hi == 15u || lo == 15u || rs == 15u || rm == 15u || hi == lo) { Interp(ins, pc, false); return false; }
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            if (sign) e.smull(0, G(rm), G(rs)); else e.umull(0, G(rm), G(rs));
            if (acc) {
                e.mov(1, G(lo));
                e.addx(1, 1, G(hi), 32);
                e.addx(0, 0, 1);
            }
            e.mov(G(lo), 0);
            e.lsrx(G(hi), 0, 32);
            CondEnd(site, hfBefore, false);
            return false;
        }
        if ((ins & 0x0E000090u) == 0x00000090u && ((ins >> 5) & 3u) != 0) return HalfStore(ins, pc);
        if ((ins & 0x0FFF0FFFu) == 0x010F0000u && ((ins >> 12) & 15u) != 15u) { // MRS rd, CPSR
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            const int rd = G((ins >> 12) & 15u);
            e.ldr(16, CPU, kCpsr);                // everything but the flags is kept in memory
            e.andImm(16, 16, 0x0FFFFFFFu);
            e.orr(rd, 16, FL);
            CondEnd(site, hfBefore, false);
            return false;
        }
        if ((ins & 0x0FBF0FFFu) == 0x010F0000u) { Interp(ins, pc, false); return false; } // MRS
        if ((ins & 0x0FB0FFF0u) == 0x0120F000u || (ins & 0x0FB0F000u) == 0x0320F000u) { // MSR
            // Ends the block (the helper may leave for the run loop), but normally continues with the next one.
            e.movi(1, ins);
            e.movi(2, pc);
            e.blto(S->thunk[T_MSR]);
            hf = HF_NZCV;
            ExitDirect(pc + 4u);
            return true;
        }
        if ((ins & 0x0C000000u) == 0x00000000u) return DataProc(ins, pc, idx);
        if ((ins & 0x0E000010u) == 0x06000010u) { Interp(ins, pc, true); return true; } // undefined: IOSU syscall
        if ((ins & 0x0C000000u) == 0x04000000u) return LoadStore(ins, pc, idx);
        if ((ins & 0x0E000000u) == 0x08000000u) return BlockXfer(ins, pc, idx);
        Interp(ins, pc, true);
        return true;
    }

    // Thumb-1 shares the ARM ALU and flag rules. Feed equivalent operand
    // fields to DataProc only for forms that it handles entirely in-line.
    bool Thumb(uint32_t ins, uint32_t pc, uint32_t idx) {
        const unsigned top = ins >> 11, d = ins & 7, s = (ins >> 3) & 7;
        const unsigned r = (ins >> 8) & 7, imm = ins & 255;
        constexpr uint32_t immediate = 1u << 25;
        auto alu = [&](unsigned op, unsigned rd, unsigned rn, unsigned operand) {
            return DataProc(0xE0100000u | (op << 21) | (rn << 16) | (rd << 12) | operand, pc, idx);
        };
        if (top < 3) return alu(13, d, 0, s | (top << 5) | (((ins >> 6) & 31) << 7));
        if (top == 3) return alu((ins & 512) ? 2 : 4, d, s, ((ins >> 6) & 7) | ((ins & 1024) ? immediate : 0));
        if (top < 8) {
            constexpr unsigned ops[] = {13, 10, 4, 2};
            return alu(ops[top - 4], r, r, immediate | imm);
        }
        if ((ins & 0xfc00) == 0x4000) {
            unsigned op = (ins >> 6) & 15;
            if (op == 9) return alu(3, d, s, immediate); // NEG
            if (op < 2 || op == 5 || op == 6 || op == 8 || op == 10 ||
                op == 11 || op == 12 || op >= 14) return alu(op, d, d, s);
        }
        if ((ins & 0xfc00) == 0x4000) {
            const unsigned op = (ins >> 6) & 15;
            if (op >= 2 && op <= 4) { // LSL, LSR, ASR by register: amount 0 keeps C, 32 and more shift everything out
                e.andImm(16, G(s), 0xFFu);
                e.movz(17, 33);
                e.cmpi(16, 33);
                e.csel(16, 16, 17, LS);
                e.ubfx(17, FL, 29, 1);
                if (op == 2) {
                    // The old carry sits above bit 31; after the shift bit 32 is the carry out.
                    e.mov(1, G(d));
                    e.w(0xAA000000u | 17u << 16 | 32u << 10 | 1u << 5 | 1u); // orr x1, x1, x17, lsl #32
                    e.lslvx(1, 1, 16);
                    e.w(0xD340FC00u | 32u << 16 | 1u << 5 | 17u);            // lsr x17, x1, #32
                    e.andImm(17, 17, 1u);
                    e.mov(G(d), 1);
                } else {
                    // The old carry sits below bit 0; after the shift bit 0 is the carry out.
                    if (op == 3) e.mov(1, G(d)); else e.sxtw(1, G(d));
                    e.w(0xD37FF800u | 1u << 5 | 1u);                          // lsl x1, x1, #1
                    e.w(0xAA000000u | 17u << 16 | 1u << 5 | 1u);              // orr x1, x1, x17
                    e.w((op == 3 ? 0x9AC02400u : 0x9AC02800u) | 16u << 16 | 1u << 5 | 1u); // lsrv / asrv x1, x1, x16
                    e.andImm(17, 1, 1u);
                    e.w(0xD341FC00u | 1u << 5 | 1u);                          // lsr x1, x1, #1
                    e.mov(G(d), 1);
                }
                e.ands(ZR, G(d), G(d));
                e.mrs_nzcv(16);
                e.andImm(FL, FL, 0x30000000u);
                e.orr(FL, FL, 16);
                e.bfi(FL, 17, 29, 1);
                hf = HF_NZ;
                return false;
            }
        }
        if ((ins & 0xffc0) == 0x41c0) { // ROR by register: amount 0 keeps C, otherwise C is the new top bit
            e.andImm(16, G(s), 0xFFu);
            e.rorv(1, G(d), 16);
            e.ubfx(17, FL, 29, 1);
            e.lsr(2, 1, 31);
            e.cmpi(16, 0);
            e.csel(17, 17, 2, EQ);
            e.mov(G(d), 1);
            e.ands(ZR, G(d), G(d));
            e.mrs_nzcv(16);
            e.andImm(FL, FL, 0x30000000u);
            e.orr(FL, FL, 16);
            e.bfi(FL, 17, 29, 1);
            hf = HF_NZ;
            return false;
        }
        if ((ins & 0xff00) == 0x4700) { // BX / BLX
            const unsigned rs = (ins >> 3) & 15;
            if (rs == 15) e.movi(0, pc + 4); else e.mov(0, G(rs));
            if (ins & 0x80) e.movi(G(14), (pc + 2) | 1u);
            e.bto(S->exitThumbBx);
            return true;
        }
        if ((ins & 0xfc00) == 0x4400) {
            unsigned rd = d | ((ins >> 4) & 8), rs = (ins >> 3) & 15;
            const unsigned hop = (ins >> 8) & 3;
            if ((hop == 0 || hop == 2) && (rd == 15) != (rs == 15)) { // ADD / MOV with pc on one side
                if (rd == 15) {
                    if (hop == 0) { e.movi(0, pc + 4); e.add(0, 0, G(rs)); } else e.mov(0, G(rs));
                    e.andImm(0, 0, 0xFFFFFFFEu);
                    e.bto(S->exitThumb);
                    return true;
                }
                e.movi(0, pc + 4);
                if (hop == 0) e.add(G(rd), G(rd), 0); else e.mov(G(rd), 0);
                return false;
            }
            if (rd != 15 && rs != 15) {
                switch ((ins >> 8) & 3) {
                case 0: e.add(G(rd), G(rd), G(rs)); return false;
                case 1: return alu(10, 0, rd, rs);
                case 2: e.mov(G(rd), G(rs)); return false;
                }
            }
        }
        if (top >= 9 && top <= 19) {
            unsigned rd = d, size = 4;
            bool load = top & 1;
            if (top == 9 || top >= 18) {
                rd = r;
                if (top == 9) e.movi(0, ((pc + 4) & ~3u) + imm * 4);
                else e.addi(0, G(13), imm * 4);
            } else if (top < 12) {
                const unsigned op = (ins >> 9) & 7;
                if ((op & 3) == 3) { Interp(ins, pc, true); return true; }
                size = 4u >> (op & 3);
                load = op >= 4;
                e.add(0, G(s), G((ins >> 6) & 7));
            } else {
                size = top < 14 ? 4 : top < 16 ? 1 : 2;
                e.addi(0, G(s), ((ins >> 6) & 31) * size);
            }
            if (load) Load(size, G(rd), pc); else Store(size, G(rd), pc);
            // On a miss, execute the original Thumb access with the exact
            // fault PC and terminate the block to recheck pending interrupts.
            auto& slow = slows.back();
            slow.kind = SL_INTERP;
            slow.ins = ins;
            slow.end = true;
            return false;
        }
        if (top == 20 || top == 21) {
            if (top == 20) e.movi(G(r), ((pc + 4) & ~3u) + imm * 4);
            else e.addi(G(r), G(13), imm * 4);
            return false;
        }
        if ((ins & 0xff00) == 0xb000) {
            e.addImm(G(13), G(13), int(ins & 127) * ((ins & 128) ? -4 : 4));
            return false;
        }
        // PUSH, POP, STMIA and LDMIA are the ARM block transfers with a fixed base and direction.
        {
            uint32_t arm = 0;
            if ((ins & 0xfe00) == 0xb400 && (ins & 0x1ff)) arm = 0xE92D0000u | (ins & 0xffu) | ((ins & 0x100) ? 0x4000u : 0u);
            else if ((ins & 0xfe00) == 0xbc00 && (ins & 0x1ff)) arm = 0xE8BD0000u | (ins & 0xffu) | ((ins & 0x100) ? 0x8000u : 0u);
            else if ((top == 24 || top == 25) && imm && !(top == 24 && (imm & (1u << r)) && (imm & ((1u << r) - 1u)))) arm = (top == 25 ? 0xE8B00000u : 0xE8A00000u) | (r << 16) | imm;
            if (arm) {
                const bool ends = BlockXfer(arm, pc, idx);
                auto& slow = slows.back(); // on a miss the interpreter runs the Thumb instruction itself
                slow.ins = ins;
                slow.end = true;
                return ends;
            }
        }
        if (top == 30) { // BL, first half
            blHiPc = pc;
            blHiVal = pc + 4 + (uint32_t(int32_t(ins << 21) >> 21) << 12);
            e.movi(G(14), blHiVal);
            return false;
        }
        if (top == 31 && idx && blHiPc == pc - 2) { // BL, second half of a pair in this block
            e.movi(G(14), (pc + 2) | 1u);
            ExitDirect(blHiVal + ((ins & 0x7ffu) << 1));
            return true;
        }
        if (top == 29) { // BLX, second half: to ARM code
            e.addImm(0, G(14), int32_t((ins & 0x7ffu) << 1));
            e.andImm(0, 0, 0xFFFFFFFCu);
            e.movi(G(14), (pc + 2) | 1u);
            e.bto(S->exitThumbBx);
            return true;
        }
        if (ins >= 0xd000 && ins < 0xde00) {
            uint32_t* skip = CondBegin((ins >> 8) & 15);
            ExitDirect(pc + 4 + int8_t(imm) * 2);
            Patch19(skip, e.p);
            ExitDirect(pc + 2);
            return true;
        }
        if (top == 28) {
            ExitDirect(pc + 4 + (int(ins & 1023) - int(ins & 1024)) * 2);
            return true;
        }
        // Interworking, SWIs, multiple transfers and remaining ALU forms.
        Interp(ins, pc, true);
        return true;
    }

    const uint32_t* Compile(uint32_t pc, const uint8_t* page, std::vector<uint32_t>& srcOut) {
        blockPc = pc;
        const uint32_t* entry = e.p;
        if (thumb) {
            // Keep the exact Thumb instruction budget, including on a
            // mid-block memory miss or transition back to the interpreter.
            uint32_t* checks[kMaxBlock];
            bool ended = false;
            while (n < kMaxBlock && !ended) {
                const uint32_t cur = pc + 2 * n;
                if (n && !(cur & 4095)) break;
                const uint8_t* q = page + (cur & 4095);
                const uint32_t ins = (uint32_t(q[0]) << 8) | q[1];
                srcOut.push_back(ins);
                checks[n] = e.p;
                e.tbnz(CYC, 31);
                e.subi(CYC, CYC, 1);
                ended = Thumb(ins, cur, n);
                ++n;
            }
            if (!ended) ExitDirect(pc + 2 * n);
            for (unsigned i = 0; i < n; ++i) {
                Patch14(checks[i], e.p);
                e.movi(0, pc + 2 * i);
                e.bto(S->exitPc);
            }
        } else {
            uint32_t* budgetSite = e.p;
            e.tbnz(CYC, 31);
            uint32_t* subSite = e.p;
            e.subi(CYC, CYC, 0);
            bool ended = false;
            while (n < kMaxBlock) {
                uint32_t cur = pc + 4u * n;
                if (n > 0 && ((cur & 0xFFFu) == 0 || (idlePc != 0 && cur == idlePc))) break;
                const uint8_t* q = page + (cur & 0xFFFu);
                uint32_t ins = (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3];
                srcOut.push_back(ins);
                uint32_t idx = n++;
                if (Insn(ins, cur, idx)) { ended = true; break; }
            }
            if (!ended) ExitDirect(pc + 4u * n);
            *subSite |= n << 10;
            for (auto& r : rems) *r.at |= (n - (r.idx + 1u)) << 10;
            // out-of-line code
            Patch14(budgetSite, e.p);
            e.movi(0, pc);
            e.bto(S->exitPc);
        }
        for (auto& st : stubs) {
            PatchB(st.site, e.p);
            e.movi(0, st.target);
            e.adr(1, st.site);
            e.bto(S->exitLink);
        }
        for (auto& sl : slows) {
            Patch19(sl.site, e.p);
            if (sl.kind == SL_READ) {
                e.mov(1, 0);
                e.movi(3, sl.pc);
                e.blto(S->thunk[sl.size == 4 ? T_R32 : sl.size == 2 ? T_R16 : T_R8]);
                if (sl.reg != 0) e.mov(sl.reg, 0);
            } else if (sl.kind == SL_WRITE) {
                e.mov(1, 0);
                e.mov(2, sl.reg);
                e.movi(3, sl.pc);
                e.blto(S->thunk[sl.size == 4 ? T_W32 : sl.size == 2 ? T_W16 : T_W8]);
            } else {
                e.movi(1, sl.ins);
                e.movi(2, sl.pc);
                e.blto(S->thunk[sl.end ? T_INTERP_END : T_INTERP]);
            }
            e.bto(sl.back);
        }
        return entry;
    }
};

inline uint64_t Key(uint32_t pc, uint32_t ppage) { return (uint64_t(ppage) << 32) | pc; }

void DoFlush(const char* why) {
    if (!S || !S->ok) return;
    S->blocks.clear();
    S->src.clear();
    S->cur = S->start;
    std::memset(S->fast, 0xFF, sizeof(FastEntry) << kFastBits);
    S->pages.clear();
    S->flushes++;
    static const bool s_hitch = debug::Value("hitch") != nullptr;
    if (s_hitch) std::printf("[HITCH] ARM JIT cache flush: %s\n", why);
}

const uint32_t* Lookup(Starbuck& c, uint32_t pc) {
    // Use the otherwise unused low address bit to separate ARM and Thumb
    // translations at the same physical and virtual address.
    const bool thumb = (c.cpsr & CPSR_T) != 0;
    if (pc & (thumb ? 1u : 3u)) return nullptr;
    const uint32_t tag = pc | uint32_t(thumb);
    const uint32_t slot = (pc >> (thumb ? 1 : 2)) & ((1u << kFastBits) - 1u);
    FastEntry& fe = S->fast[slot];
    Starbuck::TlbEntry& te = c.tlb_[(pc >> 12) & Starbuck::TLB_MASK];
    const uint32_t pageTag = pc & 0xFFFFF000u;
    if (fe.pc == tag && te.codeTag == pageTag && te.ppage == fe.ppage) return fe.code;
    uint32_t ppage = 0;
    if (!c.JitCodePage(pc, ppage)) return nullptr;
    auto sameSource = [&](const uint8_t* srcBytes, uint32_t srcOff, uint32_t n, bool th) {
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* q = srcBytes + (th ? 2u : 4u) * i;
            uint32_t ins = th ? (uint32_t(q[0]) << 8) | q[1] : (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3];
            if (ins != S->src[srcOff + i]) return false;
        }
        return true;
    };
    const uint8_t* page = c.GetBus().GetPhysPtr(ppage, 4096);
    if (!page) return nullptr;
    if (te.codeTag != pageTag) {
        // First use of the page since its TLB entry was filled (IOSU invalidates the TLB at every thread
        // switch): confirm the page's blocks once, here, and every one of them is good until the next fill.
        auto pit = S->pages.find(ppage);
        if (pit != S->pages.end()) {
            State::CodePage& cp = pit->second;
            if (__builtin_expect(S->stats, 0)) S->pageChecks++;
            if (std::memcmp(cp.snap.get(), page, 4096) != 0) {
                if (__builtin_expect(S->stats, 0)) S->pageSlowChecks++;
                bool same = true;
                for (const auto& pb : cp.blocks) if (!sameSource(page + pb.off, pb.srcOff, pb.n, pb.thumb)) { same = false; break; }
                if (same) std::memcpy(cp.snap.get(), page, 4096); // only data beside the code changed
                else DoFlush("guest code changed under a translated block");
            }
        }
        te.codeTag = pageTag;
    }
    if (fe.pc == tag && fe.ppage == ppage) return fe.code;
    if (__builtin_expect(S->stats, 0)) S->lookups++;
    auto it = S->blocks.find(Key(tag, ppage));
    if (it != S->blocks.end()) {
        fe = { tag, ppage, it->second.code };
        return it->second.code;
    }
    if (S->cur + 8192 > S->limit) DoFlush("code cache full");
    auto t0 = std::chrono::steady_clock::now();
    Compiler cc;
    cc.thumb = thumb;
    cc.idlePc = c.IdlePc();
    cc.e.p = S->cur;
    uint32_t srcOff = uint32_t(S->src.size());
    pthread_jit_write_protect_np(0);
    const uint32_t* code = cc.Compile(pc, page, S->src);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(S->cur, size_t(reinterpret_cast<uint8_t*>(cc.e.p) - reinterpret_cast<uint8_t*>(S->cur)));
    S->cur = cc.e.p;
    S->blocks[Key(tag, ppage)] = { code, srcOff, cc.n };
    S->compiled++;
    S->compileTicks += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    {
        State::CodePage& cp = S->pages[ppage];
        const uint32_t off = pc & 0xFFFu, bytes = cc.n * (thumb ? 2u : 4u);
        if (!cp.snap) { cp.snap.reset(new uint8_t[4096]); std::memcpy(cp.snap.get(), page, 4096); }
        else std::memcpy(cp.snap.get() + off, page + off, bytes); // (the rest stays as the other blocks were confirmed)
        cp.blocks.push_back({ off, srcOff, cc.n, thumb });
    }
    fe = { tag, ppage, code };
    return code;
}

bool Init() {
    static State st;
    S = &st;
    if (debug::Value("jit.off") || debug::Value("jit.arm.off")) return false;
    void* mem = mmap(nullptr, kCodeSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (mem == MAP_FAILED) {
        std::printf("[JIT] could not map executable memory for the ARM core; using the interpreter\n");
        return false;
    }
    st.base = static_cast<uint32_t*>(mem);
    st.limit = st.base + (kCodeSize - kCodeGuard) / 4u;
    st.fast = static_cast<FastEntry*>(std::malloc(sizeof(FastEntry) << kFastBits));
    std::memset(st.fast, 0xFF, sizeof(FastEntry) << kFastBits);
    st.stats = debug::Value("jit.stats") != nullptr;
    st.fbHist.assign(256, 0);
    st.fbThumb.assign(256, 0);
    st.endHist.assign(257, 0);
    pthread_jit_write_protect_np(0);
    EmitTrampolines();
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(st.base, size_t(reinterpret_cast<uint8_t*>(st.cur) - reinterpret_cast<uint8_t*>(st.base)));
    st.ok = true;
    std::printf("[JIT] Starbuck arm64 recompiler ready (%zu MiB code cache)\n", kCodeSize >> 20);
    return true;
}

} // namespace

bool Enabled() {
    static const bool ok = Init();
    return ok;
}

void FlushAll(const char* why) { DoFlush(why); }

uint64_t CompileNanos() { return S ? S->compileTicks : 0; }

uint32_t Run(Starbuck& c, uint32_t budget) {
    auto& hw = c.GetBus().HW();
    const bool slaved = hw.TimeSlavedActive();
    if (!slaved && budget > 128u) budget = 128u; // LT_TIMER advances every 128 instructions
    const bool thumb = c.cpsr & CPSR_T;
    const uint32_t* code = Lookup(c, c.r[15]);
    if (__builtin_expect(!code, 0)) {
        if (S->stats) S->stepFallbacks++;
        c.Step();
        return 1;
    }
    c.jitCycles = int32_t(budget) - 1;
    c.jitCycleAdj = 0;
    c.jitLinkSite = nullptr;
    S->enter(&c, code);
    uint32_t done = uint32_t(int32_t(budget) - 1 - (c.jitCycles + c.jitCycleAdj));
    if (__builtin_expect(done == 0, 0)) done = 1;
    const uint64_t before = c.instrCount;
    c.instrCount += done;
    if (!slaved) {
        uint32_t ticks = uint32_t((c.instrCount >> 7) - (before >> 7));
        if (ticks) hw.Tick(ticks);
    }
    if (__builtin_expect(S->stats, 0)) {
        S->insns += done; S->runs++; if (thumb) S->thumbInsns += done;
        uint32_t w = S->why;
        if (w == State::W_NONE) w = c.jitLinkSite ? State::W_LINK : (c.jitCycles + c.jitCycleAdj < 0 ? State::W_BUDGET : State::W_MISS);
        if (w == State::W_MISS) S->missPc[c.r[15]]++;
        S->whyCount[w]++; S->whyInsns[w] += done; S->why = State::W_NONE;
    }
    if (uint32_t* site = c.jitLinkSite) {
        c.jitLinkSite = nullptr;
        uint32_t target = c.r[15];
        const uint32_t idlePc = c.IdlePc();
        if ((idlePc == 0 || target != idlePc) && site >= S->start && site < S->cur) {
            uint64_t flushesBefore = S->flushes;
            const uint32_t* tcode = Lookup(c, target);
            if (tcode && S->flushes == flushesBefore) {
                pthread_jit_write_protect_np(0);
                PatchB(site, tcode);
                pthread_jit_write_protect_np(1);
                sys_icache_invalidate(site, 4);
                S->links++;
            }
        }
    }
    return done;
}

void PrintStats() {
    if (!S || !S->ok) return;
    std::printf("[ARM-JIT] Thumb instructions including fallbacks=%llu\n", (unsigned long long)S->thumbInsns);
    std::printf("[ARM-JIT] blocks=%llu code=%.1f MiB flushes=%llu links=%llu lookups=%llu runs=%llu insns=%llu (%.1f per run) compile=%.1f ms interp-calls=%llu step-fallbacks=%llu\n",
                (unsigned long long)S->compiled, double((S->cur - S->base) * 4) / (1024.0 * 1024.0),
                (unsigned long long)S->flushes, (unsigned long long)S->links, (unsigned long long)S->lookups,
                (unsigned long long)S->runs, (unsigned long long)S->insns, S->runs ? double(S->insns) / double(S->runs) : 0.0,
                double(S->compileTicks) / 1e6, (unsigned long long)S->interpCalls, (unsigned long long)S->stepFallbacks);
    static const char* const names[] = { "", "interpreted block end", "MSR changed mode", "interpreter bail", "data abort", "first use of a link", "time slice used up", "target not in the table" };
    std::printf("[ARM-JIT] runs ended by:");
    for (uint32_t i = 1; i < State::W_NUM; i++) std::printf(" %s %llu (%.0f insns each);", names[i], (unsigned long long)S->whyCount[i], S->whyCount[i] ? double(S->whyInsns[i]) / double(S->whyCount[i]) : 0.0);
    std::printf("\n[ARM-JIT] interpreted block ends by opcode bits 27:20 (100 = Thumb):");
    {
        std::vector<std::pair<uint64_t, uint32_t>> w;
        for (uint32_t i = 0; i < S->endHist.size(); i++) if (S->endHist[i]) w.push_back({ S->endHist[i], i });
        std::sort(w.begin(), w.end(), [](auto& a, auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < w.size() && i < 12; i++) std::printf(" %02x=%llu", w[i].second, (unsigned long long)w[i].first);
        std::printf("\n[ARM-JIT] code pages %zu, confirmed %llu times, block by block %llu times", S->pages.size(), (unsigned long long)S->pageChecks, (unsigned long long)S->pageSlowChecks);
        w.clear();
        for (auto& kv : S->missPc) w.push_back({ kv.second, kv.first });
        std::sort(w.begin(), w.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::printf("\n[ARM-JIT] table misses: %zu targets; most frequent:", w.size());
        for (size_t i = 0; i < w.size() && i < 10; i++) std::printf(" %08x=%llu", w[i].second, (unsigned long long)w[i].first);
        std::printf("\n");
    }
    std::vector<std::pair<uint64_t, uint32_t>> v;
    for (uint32_t i = 0; i < 256; i++) if (S->fbHist[i]) v.push_back({ S->fbHist[i], i });
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::printf("[ARM-JIT] interpreter calls by opcode bits 27:20:");
    for (size_t i = 0; i < v.size() && i < 12; i++) std::printf(" %02x=%llu", v[i].second, (unsigned long long)v[i].first);
    std::printf("\n");    v.clear();
    for (uint32_t i = 0; i < 256; i++) if (S->fbThumb[i]) v.push_back({ S->fbThumb[i], i });
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::printf("[ARM-JIT] Thumb interpreter calls by instruction bits 15:8:");
    for (size_t i = 0; i < v.size() && i < 24; i++) std::printf(" %02x=%llu", v[i].second, (unsigned long long)v[i].first);
    std::printf("\n");
}

} // namespace armjit
} // namespace console
