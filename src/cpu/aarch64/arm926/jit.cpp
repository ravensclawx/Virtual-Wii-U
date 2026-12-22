// Starbuck (ARM926EJ-S) -> AArch64 dynamic recompiler.
//
// Guest r0..r14 live in host registers for the whole time compiled code runs; the guest NZCV flags live
// in w20 (and, when known, in the host flags too: both architectures use the same flag semantics).
// Memory goes through the interpreter's software TLB inline, with out-of-line calls for everything
// else (device registers, misses, unaligned accesses). Blocks are identified by (virtual pc, physical
// page), are linked directly only within a page, and reach other pages through a small lookup table
// that is invalidated whenever the guest flushes its TLB.
#include "debug/switches.h"
#include "cpu/arm926/jit.h"
#include "console/latte/starbuck.h"
#include "console/memory.h"
#include "console/latte/latte.h"
#include "cpu/aarch64/a64_emit.h"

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

namespace cpu {
namespace {

using namespace a64;

constexpr size_t   kCodeGuard = 256u << 10;
constexpr uint32_t kMaxBlock = 48;
constexpr uint32_t kFastBits = 16;
constexpr uint64_t kBail = 1ull << 32;

// Host register assignment.
constexpr int CPU = 19, FL = 20, TLB = 21, CYC = 22;
inline int G(uint32_t r) { return r <= 8u ? int(7u + r) : int(14u + r); } // r0-r8: w7-w15, r9-r14: w23-w28

constexpr uint32_t kR            = offsetof(Arm926, r);
constexpr uint32_t kCpsr         = offsetof(Arm926, cpsr);
constexpr uint32_t kCycles       = offsetof(Arm926, jitCycles);
constexpr uint32_t kGen          = offsetof(Arm926, jitGen);
constexpr uint32_t kLink         = offsetof(Arm926, jitLinkSite);
constexpr uint32_t kSpsrPtr      = offsetof(Arm926, jitSpsrPtr);
constexpr uint32_t kRUsr         = offsetof(Arm926, rUsr_);
constexpr uint32_t kCp15Sctlr    = offsetof(Arm926, cp15Sctlr_);
constexpr uint32_t kCp15Ttb      = offsetof(Arm926, cp15Ttb_);
constexpr uint32_t kCp15Dacr     = offsetof(Arm926, cp15Dacr_);
constexpr uint32_t kCp15Dfsr     = offsetof(Arm926, cp15Dfsr_);
constexpr uint32_t kCp15Ifsr     = offsetof(Arm926, cp15Ifsr_);
constexpr uint32_t kCp15Far      = offsetof(Arm926, cp15Far_);
constexpr uint32_t kCp15FcssePid = offsetof(Arm926, cp15FcssePid_);
constexpr uint32_t kCp15ContextId = offsetof(Arm926, cp15ContextId_);
constexpr uint64_t kTlb          = offsetof(Arm926, tlb_);
static_assert(kR + 64u < 252u && kCpsr < 4096u && kCycles < 4096u && kGen < 4096u && kLink < 4096u);
static_assert(kSpsrPtr < 4096u && kRUsr + 28u < 4096u && kCp15ContextId < 4096u);
static_assert((kLink & 7u) == 0 && (kSpsrPtr & 7u) == 0 && (kR & 3u) == 0);
static_assert(sizeof(Arm926::TlbEntry) == 32 && offsetof(Arm926::TlbEntry, jitTag) == 16 &&
              offsetof(Arm926::TlbEntry, jitAddend) == 24 &&
              offsetof(Arm926::TlbEntry, ppage) == 4 && offsetof(Arm926::TlbEntry, codeTag) == 20 && Arm926::TLB_SIZE == 4096);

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

enum Thunk { T_R8, T_R16, T_R32, T_W8, T_W16, T_W32, T_INTERP, T_INTERP_END, T_MSR, T_AFTER_IO, T_NUM };

} // namespace

struct ArmJit::State {
    bool ok = false;
    bool stats = false;
    bool bigEndian = true;
    size_t codeSize = 0;
    const char* name = "ARM926";
    uint32_t cacheType = 0x1D112152u;
    ArmJit::AfterIoFn afterIo = nullptr;
    uint32_t* base = nullptr;
    uint32_t* cur = nullptr;
    uint32_t* start = nullptr; // first block (after the trampolines)
    uint32_t* limit = nullptr;
    FastEntry* fast = nullptr;
    // Per physical page with translated code: its blocks, and a copy of the page in which the bytes
    // of every block are as that block was translated. A page that still equals the copy needs no
    // block-by-block comparison.
    struct PageBlock { uint32_t off, srcOff, n; bool thumb; };
    struct CodePage { std::vector<PageBlock> blocks; std::unique_ptr<uint8_t[]> snap; };
    std::unordered_map<uint32_t, CodePage> pages;
    uint64_t pageChecks = 0, pageSlowChecks = 0;
    std::unordered_map<uint64_t, Block> blocks;
    std::vector<uint32_t> src;
    void (*enter)(Arm926*, const uint32_t*) = nullptr;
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

    ~State() {
        if (fast) std::free(fast);
        if (base) munmap(base, codeSize);
    }
};

namespace {

using State = ArmJit::State;

// ---------------------------------------------------------------- helpers called from compiled code

uint64_t HRead8(Arm926* c, uint32_t addr, uint32_t, uint32_t pc) {
    uint32_t v = c->MemRead8(addr);
    if (c->JitDataAbort(pc)) { static_cast<State*>(c->jitState)->why = State::W_IO; return kBail; }
    return v;
}
uint64_t HRead16(Arm926* c, uint32_t addr, uint32_t, uint32_t pc) {
    uint32_t v = c->MemRead16(addr);
    if (c->JitDataAbort(pc)) { static_cast<State*>(c->jitState)->why = State::W_IO; return kBail; }
    return v;
}
uint64_t HRead32(Arm926* c, uint32_t addr, uint32_t, uint32_t pc) {
    uint32_t v = c->MemRead32(addr);
    if (c->JitDataAbort(pc)) { static_cast<State*>(c->jitState)->why = State::W_IO; return kBail; }
    return v;
}
uint64_t HWrite8(Arm926* c, uint32_t addr, uint32_t val, uint32_t pc) {
    c->MemWrite8(addr, uint8_t(val));
    if (c->JitDataAbort(pc)) { static_cast<State*>(c->jitState)->why = State::W_IO; return kBail; }
    if (c->jitAfterIo) c->jitAfterIo(*c);
    return 0;
}
uint64_t HWrite16(Arm926* c, uint32_t addr, uint32_t val, uint32_t pc) {
    c->MemWrite16(addr, uint16_t(val));
    if (c->JitDataAbort(pc)) { static_cast<State*>(c->jitState)->why = State::W_IO; return kBail; }
    if (c->jitAfterIo) c->jitAfterIo(*c);
    return 0;
}
uint64_t HWrite32(Arm926* c, uint32_t addr, uint32_t val, uint32_t pc) {
    c->MemWrite32(addr, val);
    if (c->JitDataAbort(pc)) { static_cast<State*>(c->jitState)->why = State::W_IO; return kBail; }
    if (c->jitAfterIo) c->jitAfterIo(*c);
    return 0;
}
uint64_t HInterp(Arm926* c, uint32_t ins, uint32_t pc, uint32_t) {
    State* S = static_cast<State*>(c->jitState);
    if (__builtin_expect(S->stats, 0)) { S->interpCalls++; if (c->cpsr & 0x20u) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++; }
    if (c->JitInterpret(ins, pc) || c->waiting || c->halted || c->resetRequest) { S->why = State::W_INTERP_BAIL; return kBail; }
    return 0;
}
uint64_t HInterpEnd(Arm926* c, uint32_t ins, uint32_t pc, uint32_t) {
    State* S = static_cast<State*>(c->jitState);
    if (__builtin_expect(S->stats, 0)) { S->interpCalls++; if (c->cpsr & 0x20u) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++; }
    if (__builtin_expect(S->stats, 0)) { S->why = State::W_INTERP_END; S->endHist[(c->cpsr & 0x20u) ? 0x100u : (ins >> 20) & 0xFFu]++; }
    c->JitInterpret(ins, pc);
    return kBail;
}

// MSR slow path (mode/Thumb change or USR mode control-bit mask).
uint64_t HMsr(Arm926* c, uint32_t ins, uint32_t pc, uint32_t) {
    State* S = static_cast<State*>(c->jitState);
    if (__builtin_expect(S->stats, 0)) { S->interpCalls++; if (c->cpsr & 0x20u) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++; }
    const uint32_t before = c->cpsr;
    if (c->JitInterpret(ins, pc)) { S->why = State::W_MSR; return kBail; }
    if ((c->cpsr ^ before) & 0x3Fu) { S->why = State::W_MSR; return kBail; }
    if (c->jitAfterIo) c->jitAfterIo(*c);
    return 0;
}

// Called from inline MSR CPSR when IRQ/FIQ bits transition from masked (1) to unmasked (0).
// If an interrupt is already pending, bail out immediately at pc + 4 so it is taken on the exact boundary.
uint64_t HAfterIo(Arm926* c, uint32_t nextPc, uint32_t rem, uint32_t) {
    if (c->jitAfterIo) c->jitAfterIo(*c);
    if (c->jitCycles < 0) {
        c->jitCycleAdj += int32_t(rem);
        c->r[15] = nextPc;
        return kBail;
    }
    return 0;
}

// ---------------------------------------------------------------- trampolines

void EmitTrampolines(State* S) {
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

    S->enter = reinterpret_cast<void (*)(Arm926*, const uint32_t*)>(e.p);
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

    using Helper = uint64_t (*)(Arm926*, uint32_t, uint32_t, uint32_t);
    static const Helper helpers[T_NUM] = { HRead8, HRead16, HRead32, HWrite8, HWrite16, HWrite32, HInterp, HInterpEnd, HMsr, HAfterIo };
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
    State* S = nullptr;
    bool bigEndian = true;
    Asm e;
    bool thumb = false;
    uint32_t idlePc = 0;
    uint32_t blockPc = 0;
    uint32_t blHiPc = ~0u, blHiVal = 0; // the first half of a Thumb BL translated last, and the lr it sets
    uint32_t n = 0;
    int hf = HF_NONE; // which guest flags the host flags currently mirror

    enum { SL_READ, SL_WRITE, SL_INTERP, SL_MSR, SL_AFTER_IO };
    struct Slow { uint32_t* site; uint32_t* back; uint8_t kind, size; int8_t reg; uint32_t pc, ins; bool end = false; uint32_t idx = 0; };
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
        if (size == 4)      { e.ldr_x(dst, 4, 0);  if (bigEndian) e.rev(dst, dst); }
        else if (size == 2) { e.ldrh_x(dst, 4, 0); if (bigEndian) e.rev16(dst, dst); }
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
        if (size == 4)      { if (bigEndian) { e.rev(5, src); e.str_x(5, 4, 0); } else e.str_x(src, 4, 0); }
        else if (size == 2) { if (bigEndian) { e.rev16(5, src); e.strh_x(5, 4, 0); } else e.strh_x(src, 4, 0); }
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
        const bool userBank = Sb && (!L || !hasPc);
        if ((Sb && !userBank) || rn == 15u || count == 0 || (!L && hasPc) || baseStoredLate) {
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
        if (userBank) {
            // Fast path when in SVC/IRQ/ABT/UND (modes 0x12..0x1B): r0..r12 are live, r13..r14 are in rUsr_[5..6].
            // USR (0x10), FIQ (0x11) and SYS (0x1F) fail `(mode - 0x12) <= 0x0C` and fall back to the interpreter.
            e.ldr(16, CPU, kCpsr);
            e.andImm(16, 16, 0x1Fu);
            e.subi(16, 16, 0x12u);
            e.cmpi(16, 0x0Cu);
            e.cset(16, HI);
            e.orr(2, 2, 16);
            hf = HF_NONE;
        }
        uint32_t* slowSite = e.p;
        e.cbnz(2);
        e.addx_uxtw(4, 4, 0);
        uint32_t k = 0;
        for (uint32_t i = 0; i < 16; i++) {
            if (!((list >> i) & 1u)) continue;
            if (L) {
                if (userBank && (i == 13u || i == 14u)) {
                    e.ldr(16, 4, 4u * k);
                    if (bigEndian) e.rev(16, 16);
                    e.str(16, CPU, kRUsr + (i - 8u) * 4u);
                } else if (bigEndian) {
                    e.ldr(16, 4, 4u * k);
                    e.rev(i == 15u ? 0 : G(i), 16);
                } else {
                    e.ldr(i == 15u ? 0 : G(i), 4, 4u * k);
                }
            } else {
                if (userBank && (i == 13u || i == 14u)) {
                    e.ldr(16, CPU, kRUsr + (i - 8u) * 4u);
                    if (bigEndian) e.rev(16, 16);
                    e.str(16, 4, 4u * k);
                } else if (bigEndian) {
                    e.rev(16, G(i));
                    e.str(16, 4, 4u * k);
                } else {
                    e.str(G(i), 4, 4u * k);
                }
            }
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
            const uint32_t cp = (ins >> 8) & 15u, crn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, crm = ins & 15u, op2 = (ins >> 5) & 7u;
            const bool load = (ins >> 20) & 1u;
            if (cp == 14u) {
                if (load && rd != 15u) {
                    uint32_t* site = CondBegin(cond);
                    const int hfBefore = hf;
                    e.movz(G(rd), 0);
                    CondEnd(site, hfBefore, false);
                }
                return false;
            }
            if (cp != 15u) { Interp(ins, pc, true); return true; }
            if (load) {
                if (crn == 7u && (crm == 10u || crm == 14u) && op2 == 3u) {
                    uint32_t* site = CondBegin(cond);
                    const int hfBefore = hf;
                    if (rd == 15u) { e.movi(FL, 0x40000000u); hf = HF_NONE; }
                    else e.movi(G(rd), 0x40000000u);
                    CondEnd(site, hfBefore, false);
                    return false;
                }
                if (rd != 15u && (crn <= 3u || crn == 5u || crn == 6u || crn == 13u)) {
                    uint32_t* site = CondBegin(cond);
                    const int hfBefore = hf;
                    if (crn == 0u) {
                        if (op2 == 0u) e.movi(G(rd), 0x41069265u);
                        else if (op2 == 1u) e.movi(G(rd), S->cacheType);
                        else e.movz(G(rd), 0);
                    } else if (crn == 1u) e.ldr(G(rd), CPU, kCp15Sctlr);
                    else if (crn == 2u) e.ldr(G(rd), CPU, kCp15Ttb);
                    else if (crn == 3u) e.ldr(G(rd), CPU, kCp15Dacr);
                    else if (crn == 5u) e.ldr(G(rd), CPU, op2 == 1u ? kCp15Ifsr : kCp15Dfsr);
                    else if (crn == 6u) e.ldr(G(rd), CPU, kCp15Far);
                    else e.ldr(G(rd), CPU, op2 == 1u ? kCp15ContextId : kCp15FcssePid);
                    CondEnd(site, hfBefore, false);
                    return false;
                }
                Interp(ins, pc, false);
                return false;
            }
            // Data-cache and write-buffer maintenance does nothing here; IOSU runs it in long loops.
            if (crn == 7u && !(crm == 0u && op2 == 4u) && !(crm == 8u && op2 == 2u) && crm != 5u && crm != 7u) return false;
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
        if ((ins & 0x0FBF0FFFu) == 0x010F0000u && ((ins >> 12) & 15u) != 15u) { // MRS rd, CPSR / SPSR
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            const int rd = G((ins >> 12) & 15u);
            if ((ins & (1u << 22)) == 0) {
                e.ldr(16, CPU, kCpsr);                // everything but the flags is kept in memory
                e.andImm(16, 16, 0x0FFFFFFFu);
                e.orr(rd, 16, FL);
            } else {
                // Branchless SPSR read: if jitSpsrPtr == &cpsr (USR/SYS), combine live FL flags.
                e.ldrx(0, CPU, kSpsrPtr);
                e.ldr(16, 0, 0);
                e.addix(1, CPU, kCpsr);
                e.cmpx(0, 1);
                e.andImm(2, 16, 0x0FFFFFFFu);
                e.orr(2, 2, FL);
                e.csel(rd, 2, 16, EQ);
                hf = HF_NONE;
            }
            CondEnd(site, hfBefore, false);
            return false;
        }
        if ((ins & 0x0FBF0FFFu) == 0x010F0000u) { Interp(ins, pc, false); return false; } // MRS pc
        if ((ins & 0x0FB0FFF0u) == 0x0120F000u || (ins & 0x0FB0F000u) == 0x0320F000u) { // MSR CPSR / SPSR
            const bool isImm = (ins & (1u << 25)) != 0;
            const bool useSpsr = (ins & (1u << 22)) != 0;
            uint32_t mask = 0;
            if (ins & (1u << 16)) mask |= 0x000000FFu;
            if (ins & (1u << 17)) mask |= 0x0000FF00u;
            if (ins & (1u << 18)) mask |= 0x00FF0000u;
            if (ins & (1u << 19)) mask |= 0xFF000000u;
            uint32_t* site = CondBegin(cond);
            const int hfBefore = hf;
            auto loadVal = [&](int dst) {
                if (isImm) e.movi(dst, Ror32(ins & 0xFFu, ((ins >> 8) & 15u) * 2u));
                else if ((ins & 15u) == 15u) e.movi(dst, pc + 8u);
                else e.mov(dst, G(ins & 15u));
            };
            if (mask == 0u) {
                // No fields selected: architectural no-op.
            } else if (useSpsr) {
                loadVal(0);
                e.ldrx(1, CPU, kSpsrPtr);
                e.addix(2, CPU, kCpsr);
                e.cmpx(1, 2);
                uint32_t* skip = e.p;
                e.bcond(EQ); // USR/SYS: SetSPSR is a no-op
                if (mask == 0xFFFFFFFFu) {
                    e.str(0, 1, 0);
                } else {
                    e.ldr(2, 1, 0);
                    e.andImm(2, 2, ~mask);
                    e.andImm(0, 0, mask);
                    e.orr(2, 2, 0);
                    e.str(2, 1, 0);
                }
                Patch19(skip, e.p);
                hf = HF_NONE;
            } else if (mask == 0xFF000000u) {
                // Flags-only MSR CPSR_f: works identically in every mode (including USR).
                loadVal(0);
                e.andImm(FL, 0, 0xF0000000u);
                e.ldr(2, CPU, kCpsr);
                e.andImm(2, 2, 0x00FFFFFFu);
                e.andImm(1, 0, 0x0F000000u);
                e.orr(2, 2, 1);
                e.str(2, CPU, kCpsr);
                hf = HF_NONE;
            } else {
                // Control / mixed MSR CPSR: inline when privileged and mode/Thumb bits are unchanged.
                loadVal(0);
                e.ldr(2, CPU, kCpsr);
                e.andImm(3, 2, 0x1Fu);
                e.cmpi(3, 0x10u); // MODE_USR -> slow path (control fields ignored)
                e.cset(4, EQ);
                e.andImm(1, 2, ~mask);
                e.andImm(3, 0, mask);
                e.orr(1, 1, 3);
                if (mask & 0x3Fu) {
                    e.eor(3, 1, 2);
                    e.andImm(3, 3, 0x3Fu);
                    e.orr(4, 4, 3);
                }
                uint32_t* msrSlow = e.p;
                e.cbnz(4);
                e.str(1, CPU, kCpsr);
                if (mask & 0xF0000000u) e.andImm(FL, 1, 0xF0000000u);
                if (mask & 0xC0u) {
                    // Only call JitAfterIo when I or F transitioned 1 -> 0 (unmasked an interrupt).
                    e.bic(3, 2, 1);
                    e.andImm(3, 3, 0xC0u);
                    uint32_t* unmaskSite = e.p;
                    e.cbnz(3);
                    slows.push_back({ unmaskSite, e.p, SL_AFTER_IO, 0, 0, pc, ins, false, idx });
                }
                slows.push_back({ msrSlow, e.p, SL_MSR, 0, 0, pc, ins, false, idx });
                hf = HF_NONE;
            }
            CondEnd(site, hfBefore, false);
            return false;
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
            if (op == 13) { // MUL rd, rs (sets N, Z; preserves C, V)
                e.mul(G(d), G(d), G(s));
                e.ands(ZR, G(d), G(d));
                e.mrs_nzcv(16);
                e.andImm(FL, FL, 0x30000000u);
                e.orr(FL, FL, 16);
                hf = HF_NZ;
                return false;
            }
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
            bool signExt = false;
            if (top == 9 || top >= 18) {
                rd = r;
                if (top == 9) e.movi(0, ((pc + 4) & ~3u) + imm * 4);
                else e.addi(0, G(13), imm * 4);
            } else if (top < 12) {
                const unsigned op = (ins >> 9) & 7;
                if (op == 3) { size = 1; load = true; signExt = true; }      // LDRSB
                else if (op == 7) { size = 2; load = true; signExt = true; } // LDRSH
                else { size = 4u >> (op & 3); load = op >= 4; }
                e.add(0, G(s), G((ins >> 6) & 7));
            } else {
                size = top < 14 ? 4 : top < 16 ? 1 : 2;
                e.addi(0, G(s), ((ins >> 6) & 31) * size);
            }
            if (load) {
                Load(size, G(rd), pc);
                auto& slow = slows.back();
                slow.kind = SL_INTERP;
                slow.ins = ins;
                slow.end = true;
                if (signExt) {
                    if (size == 1) e.sxtb(G(rd), G(rd));
                    else e.sxth(G(rd), G(rd));
                }
            } else {
                Store(size, G(rd), pc);
                auto& slow = slows.back();
                slow.kind = SL_INTERP;
                slow.ins = ins;
                slow.end = true;
            }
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
        if (top == 31) { // BL, second half (paired in-block or standalone across page/budget boundary)
            if (idx && blHiPc == pc - 2) {
                e.movi(G(14), (pc + 2) | 1u);
                ExitDirect(blHiVal + ((ins & 0x7ffu) << 1));
            } else {
                e.addImm(0, G(14), int32_t((ins & 0x7ffu) << 1));
                e.movi(G(14), (pc + 2) | 1u);
                uint32_t* odd = e.p;
                e.tbnz(0, 0);
                e.bto(S->exitThumb);
                Patch14(odd, e.p);
                e.bto(S->exitPc);
            }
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
                const uint32_t ins = bigEndian ? ((uint32_t(q[0]) << 8) | q[1])
                                               : (uint32_t(q[0]) | (uint32_t(q[1]) << 8));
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
                uint32_t ins = bigEndian
                    ? ((uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3])
                    : (uint32_t(q[0]) | (uint32_t(q[1]) << 8) | (uint32_t(q[2]) << 16) | (uint32_t(q[3]) << 24));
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
            } else if (sl.kind == SL_AFTER_IO) {
                e.movi(1, sl.pc + 4u);
                e.movi(2, n > sl.idx + 1u ? (n - (sl.idx + 1u)) : 0u);
                e.blto(S->thunk[T_AFTER_IO]);
                e.bto(sl.back);
                continue;
            } else if (sl.kind == SL_MSR) {
                if (n > sl.idx + 1u) e.addi(CYC, CYC, n - (sl.idx + 1u));
                e.movi(1, sl.ins);
                e.movi(2, sl.pc);
                e.blto(S->thunk[T_MSR]);
                e.movi(0, sl.pc + 4u);
                e.bto(S->exitArm);
                continue;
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

void DoFlush(State* S, const char* why) {
    if (!S || !S->ok) return;
    S->blocks.clear();
    S->src.clear();
    S->cur = S->start;
    std::memset(S->fast, 0xFF, sizeof(FastEntry) << kFastBits);
    S->pages.clear();
    S->flushes++;
    static const bool s_hitch = debug::Value("hitch") != nullptr;
    if (s_hitch) std::printf("[HITCH] %s ARM JIT cache flush: %s\n", S->name, why);
}

const uint32_t* Lookup(State* S, Arm926& c, uint32_t pc, uint32_t idlePc) {
    // Use the otherwise unused low address bit to separate ARM and Thumb
    // translations at the same physical and virtual address.
    const bool thumb = (c.cpsr & CPSR_T) != 0;
    if (pc & (thumb ? 1u : 3u)) return nullptr;
    const uint32_t tag = pc | uint32_t(thumb);
    const uint32_t slot = (pc >> (thumb ? 1 : 2)) & ((1u << kFastBits) - 1u);
    FastEntry& fe = S->fast[slot];
    Arm926::TlbEntry& te = c.tlb_[(pc >> 12) & Arm926::TLB_MASK];
    const uint32_t pageTag = pc & 0xFFFFF000u;
    if (fe.pc == tag && te.codeTag == pageTag && te.ppage == fe.ppage) return fe.code;
    uint32_t ppage = 0;
    if (!c.JitCodePage(pc, ppage)) return nullptr;
    const bool be = S->bigEndian;
    auto sameSource = [&](const uint8_t* srcBytes, uint32_t srcOff, uint32_t n, bool th) {
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* q = srcBytes + (th ? 2u : 4u) * i;
            uint32_t ins;
            if (th) ins = be ? ((uint32_t(q[0]) << 8) | q[1]) : (uint32_t(q[0]) | (uint32_t(q[1]) << 8));
            else ins = be ? ((uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3])
                          : (uint32_t(q[0]) | (uint32_t(q[1]) << 8) | (uint32_t(q[2]) << 16) | (uint32_t(q[3]) << 24));
            if (ins != S->src[srcOff + i]) return false;
        }
        return true;
    };
    const uint8_t* page = c.GetBus().GetPhysPtr(ppage, 4096);
    if (!page) return nullptr;
    if (te.codeTag != pageTag) {
        // First use of the page since its TLB entry was filled when I-cache is disabled (SCTLR.I == 0):
        // confirm the page's blocks once, here, and every one of them is good until the next fill.
        auto pit = S->pages.find(ppage);
        if (pit != S->pages.end()) {
            State::CodePage& cp = pit->second;
            if (__builtin_expect(S->stats, 0)) S->pageChecks++;
            if (std::memcmp(cp.snap.get(), page, 4096) != 0) {
                if (__builtin_expect(S->stats, 0)) S->pageSlowChecks++;
                bool same = true;
                for (const auto& pb : cp.blocks) if (!sameSource(page + pb.off, pb.srcOff, pb.n, pb.thumb)) { same = false; break; }
                if (same) std::memcpy(cp.snap.get(), page, 4096); // only data beside the code changed
                else DoFlush(S, "guest code changed under a translated block");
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
    if (S->cur + 8192 > S->limit) DoFlush(S, "code cache full");
    auto t0 = std::chrono::steady_clock::now();
    Compiler cc;
    cc.S = S;
    cc.bigEndian = be;
    cc.thumb = thumb;
    cc.idlePc = idlePc;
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

void DefaultAfterIo(Arm926& c) {
    if (c.jitCycles < 0) return;
    if (c.resetRequest || (!(c.cpsr & CPSR_I) && c.GetBus().IrqLine()) || (!(c.cpsr & CPSR_F) && c.GetBus().FiqLine())) {
        c.jitCycleAdj += c.jitCycles + 1;
        c.jitCycles = -1;
    }
}

} // namespace

ArmJit::ArmJit(std::unique_ptr<State> st) : st_(std::move(st)) {}
ArmJit::~ArmJit() = default;

std::unique_ptr<ArmJit> ArmJit::Create(bool bigEndian, size_t codeSize, const char* name,
                                       AfterIoFn afterIo, uint32_t cacheType) {
    if (debug::Value("jit.off") || debug::Value("jit.arm.off")) return nullptr;
    if (codeSize < (2u << 20)) codeSize = 2u << 20;
    void* mem = mmap(nullptr, codeSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (mem == MAP_FAILED) {
        std::printf("[JIT] could not map executable memory for %s; using the interpreter\n", name);
        return nullptr;
    }
    auto st = std::make_unique<State>();
    st->bigEndian = bigEndian;
    st->codeSize = codeSize;
    st->name = name;
    st->cacheType = cacheType;
    st->afterIo = afterIo ? afterIo : &DefaultAfterIo;
    st->base = static_cast<uint32_t*>(mem);
    st->limit = st->base + (codeSize - kCodeGuard) / 4u;
    st->fast = static_cast<FastEntry*>(std::malloc(sizeof(FastEntry) << kFastBits));
    std::memset(st->fast, 0xFF, sizeof(FastEntry) << kFastBits);
    st->stats = debug::Value("jit.stats") != nullptr;
    st->fbHist.assign(256, 0);
    st->fbThumb.assign(256, 0);
    st->endHist.assign(257, 0);
    pthread_jit_write_protect_np(0);
    EmitTrampolines(st.get());
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(st->base, size_t(reinterpret_cast<uint8_t*>(st->cur) - reinterpret_cast<uint8_t*>(st->base)));
    st->ok = true;
    std::printf("[JIT] %s arm64 recompiler ready (%zu MiB code cache, %s)\n", name, codeSize >> 20, bigEndian ? "BE" : "LE");
    return std::unique_ptr<ArmJit>(new ArmJit(std::move(st)));
}

bool ArmJit::Ok() const { return st_ && st_->ok; }
void ArmJit::FlushAll(const char* why) { DoFlush(st_.get(), why); }
uint64_t ArmJit::CompileNanos() const { return st_ ? st_->compileTicks : 0; }
uint64_t ArmJit::Flushes() const { return st_ ? st_->flushes : 0; }
uint64_t ArmJit::Compiled() const { return st_ ? st_->compiled : 0; }

uint32_t ArmJit::Run(Arm926& c, uint32_t budget, uint32_t idlePc) {
    State* S = st_.get();
    if (!S || !S->ok || budget == 0) return 0;
    const bool thumb = (c.cpsr & CPSR_T) != 0;
    const uint32_t* code = Lookup(S, c, c.r[15], idlePc);
    if (__builtin_expect(!code, 0)) {
        if (S->stats) S->stepFallbacks++;
        c.Execute();
        return 1;
    }
    c.UpdateSpsrPtr();
    c.jitState = S;
    c.jitAfterIo = S->afterIo;
    c.jitCycles = int32_t(budget) - 1;
    c.jitCycleAdj = 0;
    c.jitLinkSite = nullptr;
    S->enter(&c, code);
    uint32_t done = uint32_t(int32_t(budget) - 1 - (c.jitCycles + c.jitCycleAdj));
    if (__builtin_expect(done == 0, 0)) done = 1;
    c.instrCount += done;
    if (__builtin_expect(S->stats, 0)) {
        S->insns += done; S->runs++; if (thumb) S->thumbInsns += done;
        uint32_t w = S->why;
        if (w == State::W_NONE) w = c.jitLinkSite ? State::W_LINK : (c.jitCycles + c.jitCycleAdj < 0 ? State::W_BUDGET : State::W_MISS);
        if (w == State::W_MISS) S->missPc[c.r[15]]++;
        S->whyCount[w]++; S->whyInsns[w] += done; S->why = State::W_NONE;
    }
    if (uint32_t* site = reinterpret_cast<uint32_t*>(c.jitLinkSite)) {
        c.jitLinkSite = nullptr;
        uint32_t target = c.r[15];
        if ((idlePc == 0 || target != idlePc) && site >= S->start && site < S->cur) {
            uint64_t flushesBefore = S->flushes;
            const uint32_t* tcode = Lookup(S, c, target, idlePc);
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

void ArmJit::PrintStats() {
    State* S = st_.get();
    if (!S || !S->ok) return;
    std::printf("[%s-JIT] Thumb instructions including fallbacks=%llu\n", S->name, (unsigned long long)S->thumbInsns);
    std::printf("[%s-JIT] blocks=%llu code=%.1f MiB flushes=%llu links=%llu lookups=%llu runs=%llu insns=%llu (%.1f per run) compile=%.1f ms interp-calls=%llu step-fallbacks=%llu\n",
                S->name, (unsigned long long)S->compiled, double((S->cur - S->base) * 4) / (1024.0 * 1024.0),
                (unsigned long long)S->flushes, (unsigned long long)S->links, (unsigned long long)S->lookups,
                (unsigned long long)S->runs, (unsigned long long)S->insns, S->runs ? double(S->insns) / double(S->runs) : 0.0,
                double(S->compileTicks) / 1e6, (unsigned long long)S->interpCalls, (unsigned long long)S->stepFallbacks);
    static const char* const names[] = { "", "interpreted block end", "MSR changed mode", "interpreter bail", "data abort", "first use of a link", "time slice used up", "target not in the table" };
    std::printf("[%s-JIT] runs ended by:", S->name);
    for (uint32_t i = 1; i < State::W_NUM; i++) std::printf(" %s %llu (%.0f insns each);", names[i], (unsigned long long)S->whyCount[i], S->whyCount[i] ? double(S->whyInsns[i]) / double(S->whyCount[i]) : 0.0);
    std::printf("\n[%s-JIT] interpreted block ends by opcode bits 27:20 (100 = Thumb):", S->name);
    {
        std::vector<std::pair<uint64_t, uint32_t>> w;
        for (uint32_t i = 0; i < S->endHist.size(); i++) if (S->endHist[i]) w.push_back({ S->endHist[i], i });
        std::sort(w.begin(), w.end(), [](auto& a, auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < w.size() && i < 12; i++) std::printf(" %02x=%llu", w[i].second, (unsigned long long)w[i].first);
        std::printf("\n[%s-JIT] code pages %zu, confirmed %llu times, block by block %llu times", S->name, S->pages.size(), (unsigned long long)S->pageChecks, (unsigned long long)S->pageSlowChecks);
        w.clear();
        for (auto& kv : S->missPc) w.push_back({ kv.second, kv.first });
        std::sort(w.begin(), w.end(), [](auto& a, auto& b) { return a.first > b.first; });
        std::printf("\n[%s-JIT] table misses: %zu targets; most frequent:", S->name, w.size());
        for (size_t i = 0; i < w.size() && i < 10; i++) std::printf(" %08x=%llu", w[i].second, (unsigned long long)w[i].first);
        std::printf("\n");
    }
    std::vector<std::pair<uint64_t, uint32_t>> v;
    for (uint32_t i = 0; i < 256; i++) if (S->fbHist[i]) v.push_back({ S->fbHist[i], i });
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::printf("[%s-JIT] interpreter calls by opcode bits 27:20:", S->name);
    for (size_t i = 0; i < v.size() && i < 12; i++) std::printf(" %02x=%llu", v[i].second, (unsigned long long)v[i].first);
    std::printf("\n");
    v.clear();
    for (uint32_t i = 0; i < 256; i++) if (S->fbThumb[i]) v.push_back({ S->fbThumb[i], i });
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::printf("[%s-JIT] Thumb interpreter calls by instruction bits 15:8:", S->name);
    for (size_t i = 0; i < v.size() && i < 24; i++) std::printf(" %02x=%llu", v[i].second, (unsigned long long)v[i].first);
    std::printf("\n");
}

} // namespace cpu

namespace console {
namespace armjit {
using namespace cpu;

namespace {

constexpr size_t kStarbuckCodeSize = 64u << 20;

void StarbuckAfterIo(Arm926& c) {
    static_cast<Starbuck&>(c).JitAfterIo();
}

ArmJit* StarbuckJit() {
    static std::unique_ptr<ArmJit> s_jit = ArmJit::Create(true, kStarbuckCodeSize, "Starbuck", &StarbuckAfterIo);
    return s_jit.get();
}

} // namespace

bool Enabled() {
    ArmJit* j = StarbuckJit();
    return j && j->Ok();
}

void FlushAll(const char* why) {
    if (ArmJit* j = StarbuckJit()) j->FlushAll(why);
}

uint64_t CompileNanos() {
    ArmJit* j = StarbuckJit();
    return j ? j->CompileNanos() : 0;
}

uint32_t Run(Starbuck& c, uint32_t budget) {
    ArmJit* j = StarbuckJit();
    auto& hw = c.GetBus().HW();
    const bool slaved = hw.TimeSlavedActive();
    if (!slaved && budget > 128u) budget = 128u; // LT_TIMER advances every 128 instructions
    const uint64_t before = c.instrCount;
    const uint32_t done = j->Run(c, budget, c.IdlePc());
    if (!slaved) {
        uint32_t ticks = uint32_t((c.instrCount >> 7) - (before >> 7));
        if (ticks) hw.Tick(ticks);
    }
    return done;
}

void PrintStats() {
    if (ArmJit* j = StarbuckJit()) j->PrintStats();
}

// ---------------------------------------------------------------- differential self-test

namespace {

struct Rng {
    uint64_t s = 0x9E3779B97F4A7C15ull;
    uint32_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return uint32_t(s >> 16); }
    uint32_t below(uint32_t n) { return next() % n; }
};

const uint32_t kDst[7] = { 0, 1, 2, 3, 4, 5, 14 };      // registers the test may overwrite
uint32_t AnyDst(Rng& g) { return kDst[g.below(7)]; }
uint32_t AnySrc(Rng& g) { return g.below(8) == 0 ? 13u : g.below(13); }
uint32_t CondOf(Rng& g) { return g.below(5) < 3 ? 0xEu : g.below(14); }

uint32_t GenDataProc(Rng& g) {
    uint32_t op = g.below(16);
    uint32_t s = (op >= 8 && op <= 11) ? 1u : g.below(2);
    uint32_t rn = g.below(12) == 0 ? 15u : AnySrc(g);
    uint32_t ins = CondOf(g) << 28 | op << 21 | s << 20 | rn << 16 | AnyDst(g) << 12;
    switch (g.below(4)) {
    case 0: return ins | 1u << 25 | g.below(16) << 8 | g.below(256);
    case 1: { // immediate shift
        uint32_t amt = g.below(3) == 0 ? 0u : g.below(32);
        uint32_t rm = g.below(16) == 0 ? 15u : AnySrc(g);
        return ins | amt << 7 | g.below(4) << 5 | rm;
    }
    case 2: return ins | AnySrc(g); // plain register
    default: // register shift (amount from r6/r7 or any register)
        return ins | (g.below(2) ? 6u + g.below(2) : AnySrc(g)) << 8 | g.below(4) << 5 | 0x10u | AnySrc(g);
    }
}

uint32_t GenLoadStore(Rng& g) {
    uint32_t p = g.below(2), w = g.below(3) == 0, u = g.below(2), b = g.below(3) == 0, l = g.below(2);
    uint32_t rn = 8u + g.below(4);
    uint32_t ins = CondOf(g) << 28 | 1u << 26 | p << 24 | u << 23 | b << 22 | w << 21 | l << 20 | rn << 16 | (l ? AnyDst(g) : AnySrc(g)) << 12;
    if (g.below(2)) return ins | g.below(g.below(4) == 0 ? 0x400u : 0x40u);
    uint32_t st = g.below(3) == 0 ? g.below(3) : 0u;
    uint32_t amt = st == 0 ? g.below(3) : 1u + g.below(31);
    return ins | 1u << 25 | amt << 7 | st << 5 | (6u + g.below(2));
}

uint32_t GenHalf(Rng& g) {
    uint32_t p = g.below(2), w = g.below(3) == 0, u = g.below(2), i = g.below(2), l = g.below(2);
    uint32_t sh = l ? 1u + g.below(3) : 1u;
    uint32_t rn = 8u + g.below(4);
    uint32_t ins = CondOf(g) << 28 | p << 24 | u << 23 | i << 22 | w << 21 | l << 20 | rn << 16 | (l ? AnyDst(g) : AnySrc(g)) << 12 | 0x90u | sh << 5;
    if (i) { uint32_t off = g.below(64); return ins | (off >> 4) << 8 | (off & 15u); }
    return ins | (6u + g.below(2));
}

uint32_t GenBlock(Rng& g) {
    uint32_t l = g.below(2);
    uint32_t list = 0;
    if (l) { for (uint32_t k = 0, c = 1 + g.below(5); k < c; k++) list |= 1u << AnyDst(g); }
    else   { for (uint32_t k = 0, c = 1 + g.below(8); k < c; k++) list |= 1u << g.below(15); }
    uint32_t rn = g.below(3) == 0 ? 13u : 8u + g.below(4);
    return CondOf(g) << 28 | 4u << 25 | g.below(2) << 24 | g.below(2) << 23 | g.below(2) << 21 | l << 20 | rn << 16 | list;
}

uint32_t GenMul(Rng& g) {
    uint32_t c = CondOf(g) << 28, s = (g.below(4) == 0) << 20;
    if (g.below(2)) return c | g.below(2) << 21 | s | AnyDst(g) << 16 | AnySrc(g) << 12 | AnySrc(g) << 8 | 0x90u | AnySrc(g);
    uint32_t hi = AnyDst(g), lo = AnyDst(g);
    while (hi == lo) lo = AnyDst(g);
    return c | 1u << 23 | g.below(2) << 22 | g.below(2) << 21 | s | hi << 16 | lo << 12 | AnySrc(g) << 8 | 0x90u | AnySrc(g);
}

} // namespace

bool SelfTest(uint32_t trials) {
    if (!Enabled()) { std::printf("[TEST-ARM-JIT] recompiler is disabled\n"); return false; }
    static Bus bus;
    static Starbuck ref(bus), dut(bus);
    const uint32_t codeBase = 0x10100000u, codeSize = 0x00200000u;
    const uint32_t dataBase = 0x10800000u, dataSize = 0x8000u;
    const uint32_t ttb = 0x10004000u;
    uint8_t* code = bus.GetPhysPtr(codeBase, codeSize);
    uint8_t* data = bus.GetPhysPtr(dataBase, dataSize);
    uint8_t* tt = bus.GetPhysPtr(ttb, 0x4000);
    if (!code || !data || !tt) { std::printf("[TEST-ARM-JIT] no RAM at the test addresses\n"); return false; }
    auto be = [](uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); };
    for (uint32_t mb : { 0x100u, 0x101u, 0x102u, 0x108u }) be(tt + mb * 4u, (mb << 20) | 2u);
    for (Starbuck* c : { &ref, &dut }) {
        c->Reset(codeBase);
        c->WriteCP15(2, 0, 0, 0, ttb);
        c->WriteCP15(1, 0, 0, 0, c->ReadCP15(1, 0, 0, 0) | 1u);
    }
    // The same word decodes as MOV r0,#1 in ARM and a branch in Thumb.
    // Alternate instruction sets without a flush to probe both cache keys.
    be(code, 0xe3a00001);
    be(code + 4, 0xeafffffe);
    for (unsigned i = 0; i < 4; ++i) {
        dut.r[0] = 0;
        dut.r[15] = codeBase;
        dut.cpsr = MODE_SVC | CPSR_I | CPSR_F | ((i & 1) ? CPSR_T : 0);
        Run(dut, 1);
        if (i & 1) {
            if (dut.r[15] != codeBase + 4 + 0x3a0 * 2 || dut.r[0]) return false;
        } else if (dut.r[0] != 1 || dut.r[15] != codeBase + 4) return false;
    }
    FlushAll("replace mixed-mode test program");
    // Two blocks on one page. After a TLB invalidation the page's blocks are confirmed together at
    // the first use of any of them: a change to the second must be seen when the first runs, and a
    // change to data beside them must cost nothing.
    {
        auto runAt = [&](uint32_t pc) {
            dut.r[0] = 0;
            dut.r[15] = pc;
            dut.cpsr = MODE_SVC | CPSR_I | CPSR_F;
            Run(dut, 1);
            return dut.r[0];
        };
        const uint32_t a = codeBase + 0x40u, b = codeBase + 0x100u;
        be(code + 0x40, 0xe3a00001);  // mov r0,#1
        be(code + 0x44, 0xeafffffe);  // b .
        be(code + 0x100, 0xe3a00002); // mov r0,#2
        be(code + 0x104, 0xeafffffe);
        if (runAt(a) != 1 || runAt(b) != 2) return false;
        const uint64_t flushes = StarbuckJit()->Flushes();
        be(code + 0x200, 0x12345678); // data on the same page
        dut.WriteCP15(8, 7, 0, 0, 0);
        if (runAt(a) != 1 || runAt(b) != 2 || StarbuckJit()->Flushes() != flushes) {
            std::printf("[TEST-ARM-JIT] a data change beside translated code flushed it\n");
            return false;
        }
        be(code + 0x100, 0xe3a00007); // mov r0,#7
        dut.WriteCP15(8, 7, 0, 0, 0);
        if (runAt(a) != 1 || runAt(b) != 7) {
            std::printf("[TEST-ARM-JIT] changed code ran in its old translation\n");
            return false;
        }
        // Same with SCTLR.I (I-cache) enabled: TLB refill must still confirm the page snapshot.
        const uint32_t sctlrSaved = dut.ReadCP15(1, 0, 0, 0);
        dut.WriteCP15(1, 0, 0, 0, sctlrSaved | 0x1000u);
        be(code + 0x100, 0xe3a00009); // mov r0,#9
        dut.WriteCP15(8, 7, 0, 0, 0);
        if (runAt(a) != 1 || runAt(b) != 9) {
            std::printf("[TEST-ARM-JIT] changed code with SCTLR.I=1 ran in its old translation\n");
            dut.WriteCP15(1, 0, 0, 0, sctlrSaved);
            return false;
        }
        dut.WriteCP15(1, 0, 0, 0, sctlrSaved);
        FlushAll("end of the changed-code test");
        std::printf("[TEST-ARM-JIT] changed code and changed data on a translated page passed\n");
    }
    Rng g;
    std::vector<uint8_t> memInit(dataSize), memRef(dataSize);
    // Compare short Thumb sequences at both halfword alignments, including
    // partial budgets, backward branches, unaligned data and ARM interworking.
    const unsigned thumbTrials = std::min(trials, 50000u);
    const uint64_t compiledBefore = StarbuckJit()->Compiled();
    for (unsigned t = 0; t < thumbTrials; ++t) {
        uint32_t addr = codeBase + t * 32 + (t & 1) * 2;
        auto emit = [&](unsigned offset, unsigned op) {
            auto* p = code + (addr - codeBase) + offset;
            p[0] = uint8_t(op >> 8);
            p[1] = uint8_t(op);
        };
        for (unsigned i = 0; i < 10; ++i) {
            unsigned op = g.below(0x4400);
            switch (g.below(8)) {
            case 0: op = 0x4000 | g.below(1024); break;
            case 1: op = 0x9000 | g.below(4096); break;
            case 2: op = 0x4800 | g.below(2048); break;
            case 3: op = 0x4400 | (g.below(3) << 8) | (g.below(13) << 3) | g.below(8); break;
            case 4: // stack and multiple transfers, pc on the source side, BL
                switch (g.below(6)) {
                case 0: op = 0xb400 | g.below(256); break;                 // push {list}
                case 1: op = 0xbc00 | g.below(256); break;                 // pop {list}
                case 2: op = (g.below(2) ? 0x4678 : 0x4478) | g.below(8); break; // mov / add rd, pc
                case 3: case 4:                                              // mov rb, sp ; stmia / ldmia rb!, {list}
                    if (i < 9) {
                        const unsigned rb = g.below(8);
                        emit(2 * i, 0x4668 | rb);
                        ++i;
                        op = (g.below(2) ? 0xc800 : 0xc000) | (rb << 8) | g.below(256);
                    }
                    break;
                default:                                                     // bl forward, inside the program
                    if (i < 8) {
                        emit(2 * i, 0xf000);
                        ++i;
                        op = 0xf800 | g.below(9 - i);
                    }
                    break;
                }
                break;
            default: break;
            }
            emit(2 * i, op);
        }
        const bool framed = g.below(4) == 0;
        if (framed) { // a function frame: push {list, lr} ... pop {list, pc}, which returns to the final loop
            const unsigned list = g.below(256);
            emit(0, 0xb500 | list);
            for (unsigned i = 1; i < 9; ++i) emit(2 * i, 0x1800 | g.below(512)); // add rd, rs, rn
            emit(18, 0xbd00 | list);
        }
        emit(20, 0xd0f4 | (g.below(14) << 8)); // conditional branch to start
        emit(22, 0x4770); // bx lr
        emit(24, 0xe7fe);
        for (auto& x : ref.r) x = g.next();
        ref.r[13] = dataBase + 1024 + (framed ? 0 : g.below(4)); // the popped return address must come back whole
        ref.r[14] = (addr + 24) | 1;
        ref.r[15] = addr;
        dut.r = ref.r;
        ref.cpsr = dut.cpsr = MODE_SVC | CPSR_I | CPSR_F | CPSR_T | (g.below(16) << 28);
        const unsigned steps = 1 + g.below(30);
        std::memset(data, 0x5a, 4096);
        for (unsigned i = 0; i < steps; ++i) ref.Step();
        std::memcpy(memRef.data(), data, 4096);
        std::memset(data, 0x5a, 4096);
        unsigned done = 0;
        while (done < steps) done += Run(dut, steps - done);
        if (done != steps || dut.r != ref.r || dut.cpsr != ref.cpsr ||
            std::memcmp(data, memRef.data(), 4096)) {
            std::printf("[TEST-THUMB] mismatch at trial %u, steps %u/%u pc %08x/%08x cpsr %08x/%08x\n",
                        t, done, steps, dut.r[15], ref.r[15], dut.cpsr, ref.cpsr);
            std::printf("[TEST-THUMB] program at %08x:", addr);
            for (unsigned i = 0; i < 13; ++i) std::printf(" %02x%02x", code[(addr - codeBase) + 2 * i], code[(addr - codeBase) + 2 * i + 1]);
            std::printf("\n");
            return false;
        }
    }
    if (thumbTrials && StarbuckJit()->Compiled() == compiledBefore) return false;
    std::printf("[TEST-THUMB] %u programs passed\n", thumbTrials);
    FlushAll("switch self-test instruction set");
    uint32_t pc = codeBase, fails = 0;
    uint64_t jitInsns = 0;
    for (uint32_t t = 0; t < trials && fails < 10; t++) {
        if (pc + 256u > codeBase + codeSize) { pc = codeBase; FlushAll("self-test wrapped"); }
        uint32_t prog[16];
        uint32_t n = 0;
        const uint32_t want = 1 + g.below(7);
        while (n < want) {
            uint32_t k = g.below(100);
            if (k < 45) prog[n++] = GenDataProc(g);
            else if (k < 62) prog[n++] = GenLoadStore(g);
            else if (k < 70) prog[n++] = GenHalf(g);
            else if (k < 80) prog[n++] = GenBlock(g);
            else if (k < 86) prog[n++] = GenMul(g);
            else if (k < 88) prog[n++] = CondOf(g) << 28 | 0x016F0F10u | AnyDst(g) << 12 | AnySrc(g); // CLZ
            else if (k < 90) prog[n++] = CondOf(g) << 28 | (g.below(2) ? 0x010F0000u : 0x014F0000u) | AnyDst(g) << 12; // MRS CPSR/SPSR
            else if (k < 92) {
                uint32_t kind = g.below(4);
                if (kind == 0) prog[n++] = CondOf(g) << 28 | 0x0328F000u | g.below(16) << 8 | g.below(256); // MSR CPSR_f, #imm
                else if (kind == 1) prog[n++] = CondOf(g) << 28 | 0x0321F000u | MODE_SVC | (g.below(4) << 6); // MSR CPSR_c, #imm (SVC, I/F toggle)
                else if (kind == 2) prog[n++] = CondOf(g) << 28 | 0x0169F000u | AnySrc(g); // MSR SPSR_fc, Rm
                else prog[n++] = CondOf(g) << 28 | 0x0E100F10u | ((g.below(4) == 0 ? 1u : g.below(2) ? 2u : 3u) << 16) | (AnyDst(g) << 12); // MRC p15
            }
            else if (k < 94) { // user-bank STM^ / LDM^ (no writeback, SVC mode)
                uint32_t list = (1u << 13) | (1u << 14) | (1u << g.below(6));
                prog[n++] = CondOf(g) << 28 | 0x08400000u | (g.below(2) << 24) | (g.below(2) << 23) | (g.below(2) << 20) | ((8u + g.below(4)) << 16) | list;
            }
            else if (k < 96) prog[n++] = 0xFFFFFFFFu; // placeholder: forward branch, fixed up below
            else if (k < 98) prog[n++] = 0xFFFFFFFEu; // placeholder: indirect jump to the end
            else if (n + 2 <= want) { // push {rX, r12} ; pop {rX, pc}
                uint32_t rx = g.below(6);
                prog[n++] = 0xE92D0000u | 1u << 12 | 1u << rx;
                prog[n++] = 0xE8BD0000u | 1u << 15 | 1u << rx;
            }
        }
        for (uint32_t i = 0; i < n; i++) {
            if (prog[i] == 0xFFFFFFFFu) {
                uint32_t skip = g.below(n - i);              // lands on a later instruction or the terminator
                if (i + 1 + skip < n && (prog[i + 1 + skip] & 0xFFFF8000u) == 0xE8BD8000u) skip++; // never into a pop
                prog[i] = CondOf(g) << 28 | 0x0A000000u | g.below(2) << 24 | ((skip - 1u) & 0x00FFFFFFu);
            } else if (prog[i] == 0xFFFFFFFEu) {
                prog[i] = g.below(2) ? (CondOf(g) << 28 | 0x012FFF1Cu)   // bx r12
                                     : (CondOf(g) << 28 | 0x01A0F00Cu);  // mov pc, r12
            }
        }
        const uint32_t endPc = pc + 4u * n;
        for (uint32_t i = 0; i < n; i++) be(code + (pc - codeBase) + 4u * i, prog[i]);
        be(code + (endPc - codeBase), 0xEAFFFFFEu); // b .
        uint32_t regs[16];
        for (uint32_t i = 0; i < 16; i++) {
            uint32_t k = g.below(8);
            regs[i] = k == 0 ? 0u : k == 1 ? 0xFFFFFFFFu : k == 2 ? 0x80000000u : k == 3 ? g.below(64) : g.next() ^ (g.next() << 16);
        }
        regs[6] = g.below(4) == 0 ? g.below(256) : g.below(16) * 4u;
        regs[7] = g.below(64);
        for (uint32_t i = 8; i < 12; i++) regs[i] = dataBase + 0x4000u + g.below(64) * 4u + (g.below(6) == 0 ? g.below(4) : 0u);
        if (g.below(8) == 0) regs[8 + g.below(4)] = dataBase + 0x5000u - g.below(16) * 4u; // near a page end
        regs[12] = endPc;
        regs[13] = dataBase + 0x6000u + g.below(16) * 4u;
        regs[15] = pc;
        const uint32_t cpsr = MODE_SVC | CPSR_I | CPSR_F | (g.below(16) << 28);
        for (auto& b : memInit) b = uint8_t(g.next());
        const uint32_t steps = n + 6u;

        std::memcpy(data, memInit.data(), dataSize);
        ref.r = {}; for (uint32_t i = 0; i < 16; i++) ref.r[i] = regs[i];
        ref.cpsr = cpsr;
        ref.SetSPSR(0x60000010u ^ regs[0]);
        for (uint32_t i = 0; i < steps; i++) ref.Step();
        std::memcpy(memRef.data(), data, dataSize);

        std::memcpy(data, memInit.data(), dataSize);
        for (uint32_t i = 0; i < 16; i++) dut.r[i] = regs[i];
        dut.cpsr = cpsr;
        dut.SetSPSR(0x60000010u ^ regs[0]);
        for (uint32_t done = 0; done < steps && !(dut.cpsr & CPSR_T); ) done += Run(dut, steps - done);
        jitInsns += steps;

        bool bad = dut.cpsr != ref.cpsr || dut.GetSPSR() != ref.GetSPSR() || std::memcmp(data, memRef.data(), dataSize) != 0;
        for (uint32_t i = 0; i < 16; i++) bad |= dut.r[i] != ref.r[i];
        if (bad) {
            fails++;
            std::printf("[TEST-ARM-JIT] MISMATCH trial %u at pc=%08x:", t, pc);
            for (uint32_t i = 0; i < n; i++) std::printf(" %08x", prog[i]);
            std::printf("\n  cpsr in=%08x interp=%08x jit=%08x\n", cpsr, ref.cpsr, dut.cpsr);
            for (uint32_t i = 0; i < 16; i++)
                if (dut.r[i] != ref.r[i]) std::printf("  r%u in=%08x interp=%08x jit=%08x\n", i, regs[i], ref.r[i], dut.r[i]);
            for (uint32_t i = 0; i < 16; i++) std::printf("%s r%u=%08x", i ? "" : "  in:", i, regs[i]);
            std::printf("\n");
            for (uint32_t i = 0; i < dataSize; i++)
                if (data[i] != memRef[i]) { std::printf("  mem[%08x] interp=%02x jit=%02x\n", dataBase + i, memRef[i], data[i]); break; }
        }
        pc = endPc + 4u;
    }
    std::printf("[TEST-ARM-JIT] %u programs, %u mismatches: %s\n", trials, fails, fails ? "FAIL" : "PASS");
    // Little-endian differential self-test (DRH / GamePad ARM & Thumb mode).
    if (fails == 0) {
        struct LeRamBus final : cpu::Arm926Bus {
            std::vector<uint8_t> ram = std::vector<uint8_t>(0x100000u);
            uint8_t* GetPhysPtr(uint32_t a, uint32_t len) override { return (a < ram.size() && len <= ram.size() - a) ? ram.data() + a : nullptr; }
            uint8_t Read8(uint32_t a) override { return a < ram.size() ? ram[a] : 0; }
            uint16_t Read16(uint32_t a) override { uint16_t v = 0; if (a < ram.size() && ram.size() - a >= 2) std::memcpy(&v, &ram[a], 2); return v; }
            uint32_t Read32(uint32_t a) override { uint32_t v = 0; if (a < ram.size() && ram.size() - a >= 4) std::memcpy(&v, &ram[a], 4); return v; }
            void Write8(uint32_t a, uint8_t v) override { if (a < ram.size()) ram[a] = v; }
            void Write16(uint32_t a, uint16_t v) override { if (a < ram.size() && ram.size() - a >= 2) std::memcpy(&ram[a], &v, 2); }
            void Write32(uint32_t a, uint32_t v) override { if (a < ram.size() && ram.size() - a >= 4) std::memcpy(&ram[a], &v, 4); }
            bool IrqLine() override { return false; }
        };
        LeRamBus leBus;
        Arm926 leRef(leBus, {.bigEndian = false, .name = "LE-REF"});
        Arm926 leDut(leBus, {.bigEndian = false, .name = "LE-DUT"});
        auto leJit = ArmJit::Create(false, 4u << 20, "LE-Test");
        if (!leJit) return false;
        const uint32_t leCode = 0x10000u, leData = 0x80000u, leDataSz = 0x8000u;
        auto le32 = [&](uint32_t addr, uint32_t v) { std::memcpy(&leBus.ram[addr], &v, 4); };
        auto le16 = [&](uint32_t addr, uint16_t v) { std::memcpy(&leBus.ram[addr], &v, 2); };
        const uint32_t leTrials = std::min(trials, 20000u);
        std::vector<uint8_t> leInit(leDataSz), leRefMem(leDataSz);
        for (uint32_t t = 0; t < leTrials && fails < 10; ++t) {
            const bool isThumb = (t & 1u) != 0;
            const uint32_t basePc = leCode + (t & 0x3FFu) * 64u;
            if ((t & 0x3FFu) == 0 && t > 0) leJit->FlushAll("le test wrap");
            for (auto& b : leInit) b = uint8_t(g.next());
            uint32_t regs[16];
            for (uint32_t i = 0; i < 16; i++) regs[i] = g.next() ^ (g.next() << 16);
            for (uint32_t i = 8; i < 12; i++) regs[i] = leData + 0x4000u + g.below(64) * 4u;
            regs[13] = leData + 0x6000u + g.below(16) * 4u;
            regs[15] = basePc;
            uint32_t steps = 12;
            if (isThumb) {
                for (uint32_t i = 0; i < 8; i++) {
                    uint16_t op = uint16_t(g.below(0x4400));
                    switch (g.below(5)) {
                    case 0: op = uint16_t(0x4000u | g.below(1024)); break; // includes MUL (op=13)
                    case 1: op = uint16_t(0x5000u | g.below(4096)); break; // reg-offset LDR/STR/LDRSB/LDRSH
                    case 2: op = uint16_t(0x9000u | g.below(4096)); break; // SP-relative
                    case 3: op = uint16_t((g.below(2) ? 0xb400u : 0xbc00u) | g.below(256)); break;
                    default: break;
                    }
                    le16(basePc + 2u * i, op);
                }
                le16(basePc + 16u, 0xe7fe);
                regs[0] = leData + 0x4000u; regs[1] = g.below(64) * 4u; regs[2] = leData + 0x4100u; regs[3] = g.below(64) * 4u;
                regs[4] = leData + 0x4200u; regs[5] = g.below(64) * 4u; regs[6] = leData + 0x4300u; regs[7] = g.below(64) * 4u;
            } else {
                uint32_t n = 6;
                for (uint32_t i = 0; i < n; i++) {
                    uint32_t k = g.below(100);
                    uint32_t ins = k < 45 ? GenDataProc(g) : k < 65 ? GenLoadStore(g) : k < 80 ? GenHalf(g) : k < 92 ? GenBlock(g) : GenMul(g);
                    le32(basePc + 4u * i, ins);
                }
                le32(basePc + 4u * n, 0xeafffffeu);
                regs[6] = g.below(16) * 4u; regs[7] = g.below(32); regs[12] = basePc + 4u * n;
            }
            const uint32_t cpsr = MODE_SVC | CPSR_I | CPSR_F | (isThumb ? CPSR_T : 0u) | (g.below(16) << 28);
            std::memset(&leBus.ram[0], 0, 0x1000);
            std::memcpy(&leBus.ram[leData], leInit.data(), leDataSz);
            for (uint32_t i = 0; i < 16; i++) leRef.r[i] = regs[i];
            leRef.cpsr = cpsr;
            for (uint32_t i = 0; i < steps; i++) leRef.Step();
            std::memcpy(leRefMem.data(), &leBus.ram[leData], leDataSz);

            std::memset(&leBus.ram[0], 0, 0x1000);
            std::memcpy(&leBus.ram[leData], leInit.data(), leDataSz);
            for (uint32_t i = 0; i < 16; i++) leDut.r[i] = regs[i];
            leDut.cpsr = cpsr;
            for (uint32_t done = 0; done < steps; ) done += leJit->Run(leDut, steps - done);

            if (leDut.r != leRef.r || leDut.cpsr != leRef.cpsr || std::memcmp(&leBus.ram[leData], leRefMem.data(), leDataSz) != 0) {
                fails++;
                std::printf("[TEST-ARM-JIT-LE] MISMATCH trial %u (%s) pc=%08x/%08x cpsr=%08x/%08x insns:",
                            t, isThumb ? "Thumb" : "ARM", leDut.r[15], leRef.r[15], leDut.cpsr, leRef.cpsr);
                if (isThumb) for (uint32_t i = 0; i < 8; i++) { uint16_t v; std::memcpy(&v, &leBus.ram[basePc + 2*i], 2); std::printf(" %04x", v); }
                std::printf("\n");
                for (uint32_t i = 0; i < 16; i++) if (leDut.r[i] != leRef.r[i]) std::printf("  r%u in=%08x ref=%08x dut=%08x\n", i, regs[i], leRef.r[i], leDut.r[i]);
                for (uint32_t i = 0; i < leDataSz; i++) if (leBus.ram[leData + i] != leRefMem[i]) { std::printf("  mem[%08x] ref=%02x dut=%02x\n", leData + i, leRefMem[i], leBus.ram[leData + i]); break; }
            }
        }
        std::printf("[TEST-ARM-JIT-LE] %u programs, %u mismatches: %s\n", leTrials, fails, fails ? "FAIL" : "PASS");
    }
    PrintStats();
    (void)jitInsns;
    return fails == 0;
}

} // namespace armjit
} // namespace console
