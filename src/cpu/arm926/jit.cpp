// ARM926EJ-S (Starbuck, the DRH, the GamePad) -> x86-64 dynamic recompiler, emitted with Xbyak.
//
// A port of the arm64 one at the tag macos-final, with its design: blocks keyed by (virtual pc, physical page);
// memory through the interpreter's software TLB inline (jitTag / jitAddend), with out-of-line calls into the
// interpreter for everything else (device registers, misses, unaligned accesses); rare instructions run by the
// interpreter one at a time; direct links only within a page and a lookup table across pages that counts only
// while the TLB maps the page to the one the block came from (codeTag, confirmed against a snapshot of the page).
//
// New on x86-64: the guest's registers stay in Arm926::r and are used as memory operands (there are too few host
// registers to hold all fifteen); the flags live in r13d in the layout LAHF and SETO leave them:
//   bit 15 N (SF), bit 14 Z (ZF), bit 8 NOT C (CF as x86 leaves it after a subtraction: a borrow), bit 0 V (OF).
// "mov eax, r13d; add al, 0x7F; sahf" gives the host the guest's flags with CF = !C, so every ARM condition is a
// single jcc (HI = ja, LS = jbe, GE = jge, GT = jg, ...). SUB, SBC and CMP leave CF = !C as it is; ADD, ADC and
// CMN are followed by CMC. Right after a flag-setting arithmetic instruction the host flags are still the guest's
// and the next condition needs no SAHF.
//
// Host registers in generated code (callee-saved in both calling conventions, so they survive calls into C++):
//   rbx  Arm926*             rbp (ebp)  instructions left in the time slice, minus one (Arm926::jitCycles)
//   r12  &tlb_[0]            r13 (r13d) the guest's flags (above)
//   r14  the lookup table    r15        free (the entry trampoline's jump target)
//   rax rcx rdx r8-r11: scratch. The thunks take r10d, r11d and eax as their helper's 2nd to 4th arguments.
// rsi and rdi are callee-saved on Windows: the entry trampoline saves them too; generated code does not use them.
#include "host/perf_map.h"
#include "debug/switches.h"
#include "cpu/arm926/jit.h"
#include "cpu/arm926/arm926.h"
#include "console/latte/starbuck.h"
#include "console/memory.h"
#include "console/latte/latte.h"

#include <xbyak/xbyak.h>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

#pragma clang diagnostic ignored "-Winvalid-offsetof"

namespace cpu {
namespace {

using namespace Xbyak;
using namespace Xbyak::util;

#if defined(_WIN32)
const Reg64 A0 = rcx, A1 = rdx, A2 = r8, A3 = r9;
#else
const Reg64 A0 = rdi, A1 = rsi, A2 = rdx, A3 = rcx;
#endif

constexpr size_t   kBlockRoom = 128u << 10; // the most one block may need
constexpr uint32_t kMaxBlock = 48;
constexpr uint32_t kFastBits = 16;
constexpr uint64_t kBail = 1ull << 32;

constexpr int32_t kR             = int32_t(offsetof(Arm926, r));
constexpr int32_t kCpsr          = int32_t(offsetof(Arm926, cpsr));
constexpr int32_t kCycles        = int32_t(offsetof(Arm926, jitCycles));
constexpr int32_t kLink          = int32_t(offsetof(Arm926, jitLinkSite));
constexpr int32_t kSpsrPtr       = int32_t(offsetof(Arm926, jitSpsrPtr));
constexpr int32_t kRUsr          = int32_t(offsetof(Arm926, rUsr_));
constexpr int32_t kCp15Sctlr     = int32_t(offsetof(Arm926, cp15Sctlr_));
constexpr int32_t kCp15Ttb       = int32_t(offsetof(Arm926, cp15Ttb_));
constexpr int32_t kCp15Dacr      = int32_t(offsetof(Arm926, cp15Dacr_));
constexpr int32_t kCp15Dfsr      = int32_t(offsetof(Arm926, cp15Dfsr_));
constexpr int32_t kCp15Ifsr      = int32_t(offsetof(Arm926, cp15Ifsr_));
constexpr int32_t kCp15Far       = int32_t(offsetof(Arm926, cp15Far_));
constexpr int32_t kCp15FcssePid  = int32_t(offsetof(Arm926, cp15FcssePid_));
constexpr int32_t kCp15ContextId = int32_t(offsetof(Arm926, cp15ContextId_));
constexpr int32_t kTlb           = int32_t(offsetof(Arm926, tlb_));
static_assert(sizeof(Arm926::TlbEntry) == 32 && offsetof(Arm926::TlbEntry, ppage) == 4 &&
              offsetof(Arm926::TlbEntry, jitTag) == 16 && offsetof(Arm926::TlbEntry, codeTag) == 20 &&
              offsetof(Arm926::TlbEntry, jitAddend) == 24 && Arm926::TLB_SIZE == 4096);
static_assert((kLink & 7) == 0 && (kSpsrPtr & 7) == 0 && (kR & 3) == 0);

struct FastEntry {
    uint32_t pc;    // with bit 0 set for Thumb code
    uint32_t ppage; // the physical page the block was translated from
    const uint8_t* code;
};
static_assert(sizeof(FastEntry) == 16);

struct Block {
    const uint8_t* code;
    uint32_t srcOff; // index into State::src
    uint32_t n;
};

enum Thunk { T_R8, T_R16, T_R32, T_W8, T_W16, T_W32, T_INTERP, T_INTERP_END, T_MSR, T_AFTER_IO, T_NUM };

void* MapCode(size_t size) {
#if defined(_WIN32)
    return VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
#else
    void* m = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return m == MAP_FAILED ? nullptr : m;
#endif
}
void UnmapCode(void* p, size_t size) {
#if defined(_WIN32)
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

// A jmp rel32 whose field is at `field`: point it at `target`. Fields are 4-byte aligned, so the store is atomic.
inline void PatchRel32(uint8_t* field, const uint8_t* target) {
    const int32_t rel = int32_t(target - (field + 4));
    __atomic_store_n(reinterpret_cast<int32_t*>(field), rel, __ATOMIC_RELEASE);
}

} // namespace

struct ArmJit::State {
    bool ok = false;
    bool stats = false;
    bool bigEndian = true;
    size_t codeSize = 0;
    const char* name = "ARM926";
    uint32_t cacheType = 0x1D112152u;
    ArmJit::AfterIoFn afterIo = nullptr;
    uint8_t* base = nullptr;
    uint8_t* cur = nullptr;
    uint8_t* start = nullptr; // first block (after the trampolines)
    uint8_t* limit = nullptr;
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
    void (*enter)(Arm926*, const uint8_t*) = nullptr;
    uint8_t* exitCommon = nullptr;    // r[15] is already valid
    uint8_t* exitPc = nullptr;        // eax = next guest pc
    uint8_t* exitLink = nullptr;      // eax = next guest pc, rdx = rel32 field of the jump to link
    uint8_t* exitInterwork = nullptr; // eax = branch target, bit 0 selects Thumb
    uint8_t* exitArm = nullptr;       // eax = ARM-state target
    uint8_t* exitThumb = nullptr;     // eax = Thumb-state target (even)
    uint8_t* exitThumbBx = nullptr;   // leaving Thumb code: eax = target, bit 0 selects the state
    uint8_t* thunk[T_NUM] = {};
    // statistics
    uint64_t compiled = 0, flushes = 0, compileTicks = 0, insns = 0, runs = 0, links = 0, lookups = 0;
    uint64_t interpCalls = 0, stepFallbacks = 0, thumbInsns = 0, compileFails = 0;
    std::vector<uint64_t> fbHist, fbThumb;
    // why a run of translated code ended (statistics only)
    enum { W_NONE, W_INTERP_END, W_MSR, W_INTERP_BAIL, W_IO, W_LINK, W_BUDGET, W_MISS, W_NUM };
    uint32_t why = W_NONE;
    uint32_t idlePc = 0;              // the run's: a run never goes on into it
    uint64_t whyCount[W_NUM] = {}, whyInsns[W_NUM] = {};
    std::vector<uint64_t> endHist;
    std::unordered_map<uint32_t, uint64_t> missPc;

    ~State() {
        if (fast) std::free(fast);
        if (base) UnmapCode(base, codeSize);
    }
};

namespace {

using State = ArmJit::State;

// ---------------------------------------------------------------- helpers called from compiled code
// (core, a, b, c) -> value; bit 32 set: leave the translated code (r[15] is then valid).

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
void CountFallback(State* S, Arm926* c, uint32_t ins) {
    S->interpCalls++;
    if (c->cpsr & CPSR_T) S->fbThumb[(ins >> 8) & 0xFFu]++; else S->fbHist[(ins >> 20) & 0xFFu]++;
}
uint64_t HInterp(Arm926* c, uint32_t ins, uint32_t pc, uint32_t) {
    State* S = static_cast<State*>(c->jitState);
    if (__builtin_expect(S->stats, 0)) CountFallback(S, c, ins);
    if (c->JitInterpret(ins, pc) || c->waiting || c->halted || c->resetRequest) { S->why = State::W_INTERP_BAIL; return kBail; }
    return 0;
}
// An instruction that ends its block, run by the interpreter (system calls, exception returns, coprocessor
// operations...). The run goes on at the new pc, through the table of blocks, unless something needs the loop
// outside: an interrupt, the slice used up, a wait, a change of state, the code cache flushed, the idle loop.
uint64_t HInterpEnd(Arm926* c, uint32_t ins, uint32_t pc, uint32_t) {
    State* S = static_cast<State*>(c->jitState);
    if (__builtin_expect(S->stats, 0)) {
        CountFallback(S, c, ins);
        S->endHist[(c->cpsr & CPSR_T) ? 0x100u : (ins >> 20) & 0xFFu]++;
    }
    const uint32_t before = c->cpsr;
    const uint64_t flushes = S->flushes;
    c->JitInterpret(ins, pc);
    if (c->jitAfterIo) c->jitAfterIo(*c);
    if (c->jitCycles < 0 || c->waiting || c->halted || c->resetRequest || ((c->cpsr ^ before) & CPSR_T) ||
        S->flushes != flushes || (S->idlePc && c->r[15] == S->idlePc)) {
        S->why = State::W_INTERP_END;
        return kBail;
    }
    return 0;
}
// MSR slow path (mode or Thumb change, or the control field written in USR mode). A change of mode goes on in
// the block: the registers are read from Arm926::r, where SetMode has put the new mode's, and the TLB does not
// depend on the mode (the pages' permission bits are not checked). A change of state (Thumb) ends the run, and so
// does an interrupt the new mask lets in.
uint64_t HMsr(Arm926* c, uint32_t ins, uint32_t pc, uint32_t) {
    State* S = static_cast<State*>(c->jitState);
    if (__builtin_expect(S->stats, 0)) CountFallback(S, c, ins);
    const uint32_t before = c->cpsr;
    if (c->JitInterpret(ins, pc)) { S->why = State::W_MSR; return kBail; }
    if ((c->cpsr ^ before) & CPSR_T) { S->why = State::W_MSR; return kBail; }
    if (c->jitAfterIo) c->jitAfterIo(*c);
    if (c->jitCycles < 0) { c->r[15] = pc + ((c->cpsr & CPSR_T) ? 2u : 4u); S->why = State::W_MSR; return kBail; }
    return 0;
}
// After an inline MSR CPSR unmasked IRQ or FIQ: an interrupt already pending is taken at the next instruction.
uint64_t HAfterIo(Arm926* c, uint32_t nextPc, uint32_t, uint32_t) {
    if (c->jitAfterIo) c->jitAfterIo(*c);
    if (c->jitCycles < 0) {
        c->r[15] = nextPc;
        return kBail;
    }
    return 0;
}

// ---------------------------------------------------------------- emitter base

struct Gen : CodeGenerator {
    Gen(size_t size, void* at) : CodeGenerator(size, at) {}
    uint8_t* Here() { return const_cast<uint8_t*>(getCurr()); }
    Address R(uint32_t i) { return dword[rbx + kR + int32_t(4u * i)]; }
    Address Cpsr() { return dword[rbx + kCpsr]; }
    // d = the guest flags as the CPSR holds them (bits 31..28), from r13d.
    void FlagsToArm(const Reg32& d, const Reg32& t) {
        mov(d, r13d); and_(d, 0xC000u); shl(d, 16);
        mov(t, r13d); not_(t); and_(t, 0x100u); shl(t, 21); or_(d, t);
        mov(t, r13d); and_(t, 1u); shl(t, 28); or_(d, t);
    }
    // r13d = the flags of the CPSR value in s (s is kept).
    void ArmToFlags(const Reg32& s, const Reg32& t) {
        mov(r13d, s); shr(r13d, 16); and_(r13d, 0xC000u);
        mov(t, s); not_(t); shr(t, 21); and_(t, 0x100u); or_(r13d, t);
        mov(t, s); shr(t, 28); and_(t, 1u); or_(r13d, t);
    }
    void StoreFlags(const Reg32& t1, const Reg32& t2) {
        FlagsToArm(t1, t2);
        mov(t2, Cpsr()); and_(t2, 0x0FFFFFFFu); or_(t2, t1); mov(Cpsr(), t2);
    }
    void LoadFlags(const Reg32& t1, const Reg32& t2) { mov(t1, Cpsr()); ArmToFlags(t1, t2); }
};

// ---------------------------------------------------------------- trampolines

struct Tramp : Gen {
    State* S;
    Tramp(State* s) : Gen(64u << 10, s->base), S(s) {}

    // eax = target: jump to its block when the table has it and the TLB still maps it as translated.
    void FastLookup(bool thumb) {
        mov(ecx, eax);
        shr(ecx, thumb ? 1 : 2);
        and_(ecx, (1u << kFastBits) - 1u);
        shl(ecx, 4);
        mov(edx, eax);
        if (thumb) or_(edx, 1u);
        cmp(edx, dword[r14 + rcx]);
        jne(S->exitCommon);
        // The entry counts while the TLB maps the target's page to the page the block came from and the
        // page's blocks have been confirmed since that TLB entry was filled (codeTag).
        mov(edx, eax);
        shr(edx, 7);
        and_(edx, 0xFFFu << 5);
        mov(r8d, dword[r12 + rdx + 4]);
        cmp(r8d, dword[r14 + rcx + 4]);
        jne(S->exitCommon);
        mov(r8d, eax);
        and_(r8d, 0xFFFFF000u);
        cmp(r8d, dword[r12 + rdx + 20]);
        jne(S->exitCommon);
        jmp(ptr[r14 + rcx + 8]);
    }

    void Emit() {
        // void enter(Arm926*, const uint8_t* code)
        S->enter = reinterpret_cast<void (*)(Arm926*, const uint8_t*)>(Here());
        push(rbx); push(rbp); push(r12); push(r13); push(r14); push(r15); push(rsi); push(rdi);
        sub(rsp, 40); // 16-byte aligned at calls, with the 32 bytes Windows' convention reserves
        mov(rbx, A0);
        mov(r15, A1);
        lea(r12, ptr[rbx + kTlb]);
        mov(r14, uint64_t(reinterpret_cast<uintptr_t>(S->fast)));
        mov(ebp, dword[rbx + kCycles]);
        LoadFlags(ecx, edx);
        jmp(r15);

        align(16);
        S->exitCommon = Here();
        StoreFlags(ecx, edx);
        mov(dword[rbx + kCycles], ebp);
        add(rsp, 40);
        pop(rdi); pop(rsi); pop(r15); pop(r14); pop(r13); pop(r12); pop(rbp); pop(rbx);
        ret();

        align(16);
        S->exitPc = Here();
        mov(R(15), eax);
        jmp(S->exitCommon, T_NEAR);

        align(16);
        S->exitLink = Here();
        mov(R(15), eax);
        mov(qword[rbx + kLink], rdx);
        jmp(S->exitCommon, T_NEAR);

        align(16);
        Label toThumb;
        S->exitInterwork = Here();
        test(al, 1);
        jnz(toThumb, T_NEAR);
        S->exitArm = Here();
        and_(eax, 0xFFFFFFFCu);
        mov(R(15), eax);
        FastLookup(false);
        L(toThumb);
        and_(eax, 0xFFFFFFFEu);
        or_(Cpsr(), CPSR_T);
        S->exitThumb = Here();
        mov(R(15), eax);
        FastLookup(true);

        align(16);
        S->exitThumbBx = Here();
        {
            Label stay;
            test(al, 1);
            jnz(stay, T_NEAR);
            and_(Cpsr(), ~CPSR_T);
            jmp(S->exitArm, T_NEAR);
            L(stay);
            and_(eax, 0xFFFFFFFEu);
            jmp(S->exitThumb, T_NEAR);
        }

        using Helper = uint64_t (*)(Arm926*, uint32_t, uint32_t, uint32_t);
        static const Helper helpers[T_NUM] = { HRead8, HRead16, HRead32, HWrite8, HWrite16, HWrite32, HInterp, HInterpEnd, HMsr, HAfterIo };
        for (int t = 0; t < T_NUM; t++) {
            // Called from generated code (rsp is 8 off a multiple of 16 here). The helper gets (core, r10d, r11d, eax);
            // its result comes back in rax, with the guest flags and the budget reloaded.
            align(16);
            S->thunk[t] = Here();
            sub(rsp, 40);
            StoreFlags(ecx, edx);
            mov(dword[rbx + kCycles], ebp);
            mov(A3.cvt32(), eax);
            mov(A2.cvt32(), r11d);
            mov(A1.cvt32(), r10d);
            mov(A0, rbx);
            mov(rax, uint64_t(reinterpret_cast<uintptr_t>(helpers[t])));
            call(rax);
            add(rsp, 40);
            mov(ebp, dword[rbx + kCycles]);
            LoadFlags(ecx, edx);
            ret();
        }
        align(64);
        ready();
        S->cur = S->start = Here();
    }
};

// ---------------------------------------------------------------- compiler

inline uint32_t Ror32(uint32_t v, uint32_t s) { s &= 31u; return s ? ((v >> s) | (v << (32u - s))) : v; }

struct Compiler : Gen {
    State* S = nullptr;
    bool bigEndian = true;
    bool thumb = false;
    uint32_t idlePc = 0;
    uint32_t blockPc = 0;
    uint32_t blHiPc = ~0u, blHiVal = 0; // the first half of a Thumb BL translated last, and the lr it sets
    uint32_t n = 0;                     // instructions in the block so far
    uint32_t idx = 0;                   // the instruction being translated
    // The host flags are the guest's (after a SAHF or a flag-setting arithmetic instruction).
    bool hf = false;
    bool captured = false, condEnded = false;

    enum { SL_READ, SL_WRITE, SL_INTERP, SL_MSR, SL_AFTER_IO };
    struct Slow { Label* site; Label* back; uint8_t kind, size; uint32_t pc, ins; bool end; uint32_t idx; };
    struct Stub { uint8_t* field; uint32_t target; };
    struct RemFix { uint8_t* at; uint32_t idx; };
    std::deque<Label> labels; // (a deque: labels stay where they are)
    std::vector<Slow> slows;
    std::vector<Stub> stubs;
    std::vector<RemFix> rems;
    std::vector<Label*> bails;

    Compiler(State* s, void* at) : Gen(kBlockRoom, at), S(s) {}

    Label& NewLabel() { labels.emplace_back(); return labels.back(); }

    // Gives back the budget of the instructions after the current one when leaving an ARM block early (Thumb
    // blocks count per instruction). The amount is filled in when the block's length is known.
    void Rem() {
        if (thumb) return;
        db(0x81); db(0xC5); // add ebp, imm32
        rems.push_back({ Here(), idx });
        dd(0);
    }
    // Leaving after the current instruction ended the run (the helper raised an exception or changed the flow).
    Label& Bail() {
        if (bails.size() <= idx) bails.resize(idx + 1u, nullptr);
        if (!bails[idx]) bails[idx] = &NewLabel();
        return *bails[idx];
    }
    void BailCheck() { bt(rax, 32); jc(Bail(), T_NEAR); }

    // ---- conditions ----
    void JumpUnless(uint32_t cond, Label& l) {
        switch (cond) {
        case 0x0: jne(l, T_NEAR); break;
        case 0x1: je(l, T_NEAR); break;
        case 0x2: jc(l, T_NEAR); break;   // CS: C = !CF
        case 0x3: jnc(l, T_NEAR); break;
        case 0x4: jns(l, T_NEAR); break;
        case 0x5: js(l, T_NEAR); break;
        case 0x6: jno(l, T_NEAR); break;
        case 0x7: jo(l, T_NEAR); break;
        case 0x8: jbe(l, T_NEAR); break;  // HI: C && !Z = !CF && !ZF = ja
        case 0x9: ja(l, T_NEAR); break;
        case 0xA: jl(l, T_NEAR); break;
        case 0xB: jge(l, T_NEAR); break;
        case 0xC: jle(l, T_NEAR); break;
        default:  jg(l, T_NEAR); break;
        }
    }
    Label* CondBegin(uint32_t cond) {
        if (cond >= 0xEu) return nullptr;
        if (!hf) { mov(eax, r13d); add(al, 0x7F); sahf(); }
        hf = true;
        Label& l = NewLabel();
        JumpUnless(cond, l);
        return &l;
    }
    // After the body: the skipped path has the guest's flags in the host's; the body has them when it ended
    // with a flag capture, or never comes here.
    void CondEnd(Label* site, bool bodyLeaves) {
        condEnded = true;
        if (!site) { hf = captured; return; }
        L(*site);
        hf = bodyLeaves ? true : captured;
    }

    // ---- flags ----
    // After an x86 add/adc/sub/sbb/cmp: r13d = the guest's flags. The host flags stay the guest's.
    void CaptureArith(bool addLike) {
        if (addLike) cmc();
        lahf();
        seto(al);
        movzx(r13d, ax);
        captured = true;
    }
    enum CMode { C_KEEP, C_REG, C_ONE, C_ZERO }; // C_REG: the shifter's carry is r9d (0 or 1)
    // N and Z from edx, C as given, V kept.
    void LogicFlags(CMode cm) {
        test(edx, edx);
        lahf();
        and_(eax, 0xC000u);
        and_(r13d, cm == C_KEEP ? 0x101u : 0x1u);
        or_(r13d, eax);
        if (cm == C_REG) { xor_(r9d, 1u); shl(r9d, 8); or_(r13d, r9d); }
        else if (cm == C_ZERO) or_(r13d, 0x100u);
        captured = false;
    }
    void CarryInToCF() { bt(r13d, 8); cmc(); }   // CF = C
    void OldCarry(const Reg32& d) { mov(d, r13d); not_(d); shr(d, 8); and_(d, 1u); } // d = C

    // ---- interpreter calls ----
    void Interp(uint32_t ins, uint32_t pc, bool end) {
        mov(r10d, ins);
        mov(r11d, pc);
        call(S->thunk[end ? T_INTERP_END : T_INTERP]);
        if (end) GoOnAfterEnd(idx);
        else BailCheck();
    }
    // After HInterpEnd: leave if it says so, else the instructions after `at` are given back and the run goes on
    // at r[15] (the state, ARM or Thumb, unchanged).
    void GoOnAfterEnd(uint32_t at) {
        Label& stop = NewLabel();
        bt(rax, 32);
        jc(stop, T_NEAR);
        if (!thumb && n > at + 1u) add(ebp, n - (at + 1u));
        mov(eax, R(15));
        jmp(thumb ? S->exitThumb : S->exitArm, T_NEAR);
        L(stop);
        if (!thumb && n > at + 1u) add(ebp, n - (at + 1u));
        jmp(S->exitCommon, T_NEAR);
    }

    void ExitDirect(uint32_t target) {
        if ((target >> 12) == (blockPc >> 12) && (idlePc == 0 || target != idlePc)) {
            while ((reinterpret_cast<uintptr_t>(getCurr()) + 1u) & 3u) nop(); // the rel32 aligned, patched atomically
            db(0xE9);
            stubs.push_back({ Here(), target });
            dd(0);
        } else {
            mov(eax, target);
            jmp(thumb ? S->exitThumb : S->exitArm, T_NEAR);
        }
    }

    // ---- memory ----
    // Address in r10d; the TLB entry checked, rdx = its addend. Misses (and unaligned accesses) go to `site`.
    void TlbCheck(uint32_t size, Label& site) {
        mov(ecx, r10d);
        shr(ecx, 7);
        and_(ecx, 0xFFFu << 5);
        mov(edx, r10d);
        and_(edx, 0xFFFFF000u | (size - 1u));
        cmp(edx, dword[r12 + rcx + 16]);
        jne(site, T_NEAR);
        mov(rdx, qword[r12 + rcx + 24]);
    }
    // Address in r10d. Leaves the zero-extended value in eax.
    void Load(uint32_t size, uint32_t pc) {
        Label& site = NewLabel();
        Label& back = NewLabel();
        TlbCheck(size, site);
        if (size == 4)      { mov(eax, dword[rdx + r10]); if (bigEndian) bswap(eax); }
        else if (size == 2) { movzx(eax, word[rdx + r10]); if (bigEndian) rol(ax, 8); }
        else                movzx(eax, byte[rdx + r10]);
        L(back);
        slows.push_back({ &site, &back, SL_READ, uint8_t(size), pc, 0, false, idx });
    }
    // Address in r10d, value in r11d.
    void Store(uint32_t size, uint32_t pc) {
        Label& site = NewLabel();
        Label& back = NewLabel();
        TlbCheck(size, site);
        if (size == 4) {
            if (bigEndian) { mov(eax, r11d); bswap(eax); mov(dword[rdx + r10], eax); }
            else mov(dword[rdx + r10], r11d);
        } else if (size == 2) {
            if (bigEndian) { mov(eax, r11d); rol(ax, 8); mov(word[rdx + r10], ax); }
            else mov(word[rdx + r10], r11w);
        } else {
            mov(byte[rdx + r10], r11b);
        }
        L(back);
        slows.push_back({ &site, &back, SL_WRITE, uint8_t(size), pc, 0, false, idx });
    }

    // ---- shifts by a register (the amount is the low byte of rs) ----
    // eax = rm shifted; with wantC, r9d = the shifter's carry out (the old C for an amount of 0).
    void ShiftByReg(uint32_t type, uint32_t rm, uint32_t rs, bool wantC) {
        movzx(ecx, byte[rbx + kR + int32_t(4u * rs)]);
        if (!wantC) {
            mov(eax, R(rm));
            switch (type) {
            case 0: shl(eax, cl); xor_(edx, edx); cmp(ecx, 31); cmova(eax, edx); break;
            case 1: shr(eax, cl); xor_(edx, edx); cmp(ecx, 31); cmova(eax, edx); break;
            case 2: mov(edx, 31); cmp(ecx, 31); cmova(ecx, edx); sar(eax, cl); break;
            default: ror(eax, cl); break;
            }
            return;
        }
        mov(edx, 33);
        switch (type) {
        case 0: // the old carry above bit 31; after the shift bit 32 is the carry out
            cmp(ecx, 33); cmova(ecx, edx);
            mov(eax, R(rm));
            OldCarry(edx); shl(rdx, 32); or_(rax, rdx);
            shl(rax, cl);
            mov(r9, rax); shr(r9, 32); and_(r9d, 1u);
            break;
        case 1:
        case 2: // the old carry below bit 0; after the shift bit 0 is the carry out
            cmp(ecx, 33); cmova(ecx, edx);
            if (type == 1) mov(eax, R(rm)); else movsxd(rax, R(rm));
            add(rax, rax);
            OldCarry(edx); or_(rax, rdx);
            if (type == 1) shr(rax, cl); else sar(rax, cl);
            mov(r9d, eax); and_(r9d, 1u);
            shr(rax, 1);
            break;
        default: { // ROR: 0 keeps C; a multiple of 32 keeps the value and C is bit 31; else C is the new bit 31
            Label done;
            mov(eax, R(rm));
            OldCarry(r9d);
            test(ecx, ecx);
            jz(done);
            ror(eax, cl);
            mov(r9d, eax); shr(r9d, 31);
            L(done);
            break;
        }
        }
    }

    // ---- data processing ----
    bool DataProc(uint32_t ins, uint32_t pc) {
        const uint32_t cond = ins >> 28;
        const bool I = (ins >> 25) & 1u;
        const uint32_t op = (ins >> 21) & 15u;
        const bool Sf = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, rm = ins & 15u;
        const bool test_ = op >= 8u && op <= 11u;
        const bool logical = op < 2u || op == 8u || op == 9u || op >= 12u;
        const bool regShift = !I && (ins & 0x10u);
        const bool usesRn = op != 13u && op != 15u;
        const bool toPc = rd == 15u && !test_;

        if (test_ && !Sf) { Interp(ins, pc, false); return false; }
        if (toPc && Sf) { Interp(ins, pc, true); return true; } // exception return
        if (regShift && (((ins >> 8) & 15u) == 15u || rm == 15u || (usesRn && rn == 15u) || toPc)) {
            Interp(ins, pc, toPc);
            return toPc;
        }

        Label* site = CondBegin(cond);
        const bool wantC = Sf && logical;

        // operand 2: ecx, or the immediate
        bool mImm = false;
        uint32_t imm = 0;
        CMode cm = C_KEEP;
        if (I) {
            const uint32_t rot = ((ins >> 8) & 15u) * 2u;
            imm = Ror32(ins & 0xFFu, rot);
            mImm = true;
            if (wantC && rot) cm = (imm >> 31) ? C_ONE : C_ZERO;
        } else if (!regShift) {
            const uint32_t type = (ins >> 5) & 3u, amt = (ins >> 7) & 31u;
            if (rm == 15u) mov(ecx, pc + 8u); else mov(ecx, R(rm));
            if (amt == 0) {
                switch (type) {
                case 0: break;
                case 1: // LSR #32
                    if (wantC) { mov(r9d, ecx); shr(r9d, 31); cm = C_REG; }
                    mImm = true; imm = 0;
                    break;
                case 2: // ASR #32
                    if (wantC) { mov(r9d, ecx); shr(r9d, 31); cm = C_REG; }
                    sar(ecx, 31);
                    break;
                default: // RRX
                    CarryInToCF();
                    rcr(ecx, 1);
                    if (wantC) { setc(r9b); movzx(r9d, r9b); cm = C_REG; }
                    break;
                }
            } else {
                switch (type) {
                case 0: shl(ecx, uint8_t(amt)); break;
                case 1: shr(ecx, uint8_t(amt)); break;
                case 2: sar(ecx, uint8_t(amt)); break;
                default: ror(ecx, uint8_t(amt)); break;
                }
                // x86 leaves the last bit shifted out in CF, as ARM's shifter does (ROR: the new bit 31)
                if (wantC) { setc(r9b); movzx(r9d, r9b); cm = C_REG; }
            }
        } else {
            ShiftByReg((ins >> 5) & 3u, rm, (ins >> 8) & 15u, wantC);
            mov(ecx, eax);
            if (wantC) cm = C_REG;
        }

        if (usesRn) { if (rn == 15u) mov(edx, pc + 8u); else mov(edx, R(rn)); }
        // The operation: edx = edx op operand2
        auto B = [&](void (CodeGenerator::*fr)(const Operand&, const Operand&), void (CodeGenerator::*fi)(const Operand&, uint32_t)) {
            if (mImm) (this->*fi)(edx, imm); else (this->*fr)(edx, ecx);
        };
        auto rev = [&](bool carry) { // edx = operand2 - edx (- !C)
            if (mImm) mov(r8d, imm); else mov(r8d, ecx);
            if (carry) { bt(r13d, 8); sbb(r8d, edx); } else sub(r8d, edx);
            mov(edx, r8d);
        };
        bool arith = false, addLike = false;
        switch (op) {
        case 0x0: case 0x8: B(&CodeGenerator::and_, &CodeGenerator::and_); break;
        case 0x1: case 0x9: B(&CodeGenerator::xor_, &CodeGenerator::xor_); break;
        case 0x2: case 0xA: B(&CodeGenerator::sub, &CodeGenerator::sub); arith = true; break;
        case 0x3: rev(false); arith = true; break;
        case 0x4: case 0xB: B(&CodeGenerator::add, &CodeGenerator::add); arith = addLike = true; break;
        case 0x5: CarryInToCF(); B(&CodeGenerator::adc, &CodeGenerator::adc); arith = addLike = true; break;
        case 0x6: bt(r13d, 8); B(&CodeGenerator::sbb, &CodeGenerator::sbb); arith = true; break;
        case 0x7: rev(true); arith = true; break;
        case 0xC: B(&CodeGenerator::or_, &CodeGenerator::or_); break;
        case 0xD: if (mImm) mov(edx, imm); else mov(edx, ecx); break;
        case 0xE: if (mImm) and_(edx, ~imm); else { not_(ecx); and_(edx, ecx); } break;
        default:  if (mImm) mov(edx, ~imm); else { mov(edx, ecx); not_(edx); } break;
        }
        if (Sf) {
            if (arith) CaptureArith(addLike);
            else LogicFlags(cm);
        }
        if (toPc) {
            mov(eax, edx);
            Rem();
            jmp(S->exitArm, T_NEAR);
        } else if (!test_) {
            mov(R(rd), edx);
        }
        CondEnd(site, toPc);
        return toPc && cond == 0xEu;
    }

    // ---- LDR / STR / LDRB / STRB ----
    bool LoadStore(uint32_t ins, uint32_t pc) {
        const uint32_t cond = ins >> 28;
        const bool I = (ins >> 25) & 1u, P = (ins >> 24) & 1u, U = (ins >> 23) & 1u, Bt = (ins >> 22) & 1u;
        const bool W = (ins >> 21) & 1u, Lf = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, rm = ins & 15u;
        const uint32_t st = (ins >> 5) & 3u, amt = (ins >> 7) & 31u;
        const bool wbAny = !P || W;
        if ((I && (rm == 15u || (amt == 0 && st == 3u))) || (!Lf && rd == 15u) || (rn == 15u && wbAny)) {
            Interp(ins, pc, false);
            return false;
        }
        Label* site = CondBegin(cond);
        const uint32_t imm12 = ins & 0xFFFu;

        auto offReg = [&]() { // ecx = the shifted offset register
            if (amt == 0) {
                if (st == 0) mov(ecx, R(rm));
                else if (st == 1) xor_(ecx, ecx);
                else { mov(ecx, R(rm)); sar(ecx, 31); }
                return;
            }
            mov(ecx, R(rm));
            if (st == 0) shl(ecx, uint8_t(amt));
            else if (st == 1) shr(ecx, uint8_t(amt));
            else if (st == 2) sar(ecx, uint8_t(amt));
            else ror(ecx, uint8_t(amt));
        };
        auto applyOff = [&](const Operand& dst) { // dst = dst +- offset
            if (!I) {
                if (imm12) { if (U) add(dst, imm12); else sub(dst, imm12); }
                return;
            }
            offReg();
            if (U) add(dst, ecx); else sub(dst, ecx);
        };

        if (rn == 15u) {
            if (!I) mov(r10d, U ? pc + 8u + imm12 : pc + 8u - imm12);
            else { mov(r10d, pc + 8u); applyOff(r10d); }
        } else {
            mov(r10d, R(rn));
            if (P) applyOff(r10d);
        }

        bool leaves = false;
        if (Lf) {
            const bool wb = wbAny && rd != rn;
            Load(Bt ? 1 : 4, pc);
            if (wb) applyOff(R(rn));
            if (rd == 15u) {
                Rem();
                jmp(S->exitInterwork, T_NEAR);
                leaves = true;
            } else {
                mov(R(rd), eax);
            }
        } else {
            mov(r11d, R(rd));
            Store(Bt ? 1 : 4, pc);
            if (wbAny) applyOff(R(rn));
        }
        CondEnd(site, leaves);
        return leaves && cond == 0xEu;
    }

    // ---- LDRH / STRH / LDRSB / LDRSH ----
    bool HalfStore(uint32_t ins, uint32_t pc) {
        const uint32_t cond = ins >> 28;
        const bool P = (ins >> 24) & 1u, U = (ins >> 23) & 1u, I = (ins >> 22) & 1u, W = (ins >> 21) & 1u, Lf = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, sh = (ins >> 5) & 3u, rm = ins & 15u;
        if ((!Lf && sh != 1u) || rn == 15u || rd == 15u || (!I && rm == 15u)) { Interp(ins, pc, false); return false; }
        Label* site = CondBegin(cond);
        const uint32_t imm8 = ((ins >> 4) & 0xF0u) | (ins & 0xFu);
        auto applyOff = [&](const Operand& dst) {
            if (I) { if (imm8) { if (U) add(dst, imm8); else sub(dst, imm8); } }
            else { mov(ecx, R(rm)); if (U) add(dst, ecx); else sub(dst, ecx); }
        };
        mov(r10d, R(rn));
        if (P) applyOff(r10d);
        const bool wbAny = !P || W;
        if (Lf) {
            const bool wb = wbAny && rd != rn;
            Load(sh == 2u ? 1 : 2, pc);
            if (sh == 2u) movsx(eax, al);
            else if (sh == 3u) movsx(eax, ax);
            if (wb) applyOff(R(rn));
            mov(R(rd), eax);
        } else {
            mov(r11d, R(rd));
            Store(2, pc);
            if (wbAny) applyOff(R(rn));
        }
        CondEnd(site, false);
        return false;
    }

    // ---- LDM / STM ----
    bool BlockXfer(uint32_t ins, uint32_t pc) {
        const uint32_t cond = ins >> 28;
        const bool P = (ins >> 24) & 1u, U = (ins >> 23) & 1u, Sb = (ins >> 22) & 1u, W = (ins >> 21) & 1u, Lf = (ins >> 20) & 1u;
        const uint32_t rn = (ins >> 16) & 15u, list = ins & 0xFFFFu;
        const uint32_t count = uint32_t(__builtin_popcount(list));
        const bool hasPc = (list >> 15) & 1u;
        // A store that writes back a base which is in the list but not first stores the updated base: left to
        // the interpreter.
        const bool baseStoredLate = !Lf && W && (list & (1u << rn)) && (list & ((1u << rn) - 1u));
        const bool userBank = Sb && (!Lf || !hasPc);
        if ((Sb && !userBank) || rn == 15u || count == 0 || (!Lf && hasPc) || baseStoredLate) {
            const bool end = Sb && Lf && hasPc; // exception return
            Interp(ins, pc, end);
            return end;
        }
        Label* site = CondBegin(cond);
        const int32_t startOff = U ? (P ? 4 : 0) : (P ? -int32_t(4u * count) : -int32_t(4u * count) + 4);
        Label& slow = NewLabel();
        Label& back = NewLabel();
        mov(r10d, R(rn));
        if (startOff) add(r10d, startOff);
        mov(ecx, r10d);
        shr(ecx, 7);
        and_(ecx, 0xFFFu << 5);
        mov(edx, r10d);
        and_(edx, 0xFFFFF003u);
        xor_(edx, dword[r12 + rcx + 16]);
        if (count > 1u) { // every word must be in the same page
            mov(eax, r10d);
            and_(eax, 0xFFFu);
            add(eax, 4u * count - 4u);
            shr(eax, 12);
            or_(edx, eax);
        }
        if (userBank) {
            // Fast path in SVC/IRQ/ABT/UND (modes 0x12..0x1B): r0..r12 are live, r13..r14 are in rUsr_[5..6].
            // USR (0x10), FIQ (0x11) and SYS (0x1F) fail `(mode - 0x12) <= 0x0C` and go to the interpreter.
            mov(eax, Cpsr());
            and_(eax, 0x1Fu);
            sub(eax, 0x12u);
            cmp(eax, 0x0Cu);
            seta(al);
            movzx(eax, al);
            or_(edx, eax);
        }
        jnz(slow, T_NEAR);
        mov(rdx, qword[r12 + rcx + 24]);
        add(rdx, r10);
        uint32_t k = 0;
        for (uint32_t i = 0; i < 16; i++) {
            if (!((list >> i) & 1u)) continue;
            const Address mem = dword[rdx + int32_t(4u * k)];
            const Address reg = (userBank && (i == 13u || i == 14u)) ? dword[rbx + kRUsr + int32_t((i - 8u) * 4u)] : R(i);
            if (Lf) {
                const Reg32& v = i == 15u ? r8d : eax;
                mov(v, mem);
                if (bigEndian) bswap(v);
                if (i != 15u) mov(reg, v);
            } else {
                mov(eax, reg);
                if (bigEndian) bswap(eax);
                mov(mem, eax);
            }
            k++;
        }
        const bool wb = W && !(Lf && ((list >> rn) & 1u));
        if (wb) { if (U) add(R(rn), 4u * count); else sub(R(rn), 4u * count); }
        const bool leaves = Lf && hasPc;
        if (leaves) {
            mov(eax, r8d);
            if (thumb) jmp(S->exitThumbBx, T_NEAR); // Thumb blocks count their budget per instruction
            else { Rem(); jmp(S->exitInterwork, T_NEAR); }
        }
        L(back);
        // A pop into pc must not come back: the fast path has no code after its exit branch.
        slows.push_back({ &slow, &back, SL_INTERP, 0, pc, ins, leaves, idx });
        CondEnd(site, leaves);
        return leaves && cond == 0xEu;
    }

    // Returns true when the block ends after this instruction.
    bool Insn(uint32_t ins, uint32_t pc) {
        const uint32_t cond = ins >> 28;
        if (cond == 0xFu) {
            if ((ins & 0x0E000000u) == 0x0A000000u) { // BLX <imm>: call into Thumb code
                int32_t off = int32_t((ins & 0x00FFFFFFu) << 8) >> 6;
                off |= int32_t(((ins >> 24) & 1u) << 1);
                mov(R(14), pc + 4u);
                mov(eax, (pc + 8u + uint32_t(off)) | 1u);
                Rem();
                jmp(S->exitInterwork, T_NEAR);
                return true;
            }
            if ((ins & 0x0D70F000u) == 0x0550F000u) return false; // PLD
            Interp(ins, pc, true);
            return true;
        }
        if ((ins & 0x0FFFFFF0u) == 0x012FFF10u || (ins & 0x0FFFFFF0u) == 0x012FFF30u) { // BX / BLX Rm
            const uint32_t rm = ins & 15u;
            const bool link = (ins & 0x20u) != 0;
            Label* site = CondBegin(cond);
            if (rm == 15u) mov(eax, pc + 8u); else mov(eax, R(rm));
            if (link) mov(R(14), pc + 4u);
            Rem();
            jmp(S->exitInterwork, T_NEAR);
            CondEnd(site, true);
            return cond == 0xEu;
        }
        if ((ins & 0x0FFF0FF0u) == 0x016F0F10u) { // CLZ
            const uint32_t rm = ins & 15u, rd = (ins >> 12) & 15u;
            if (rm == 15u || rd == 15u) { Interp(ins, pc, false); return false; }
            Label* site = CondBegin(cond);
            mov(ecx, R(rm));
            mov(edx, 0xFFFFFFFFu);
            bsr(eax, ecx);
            cmovz(eax, edx);
            neg(eax);
            add(eax, 31);
            mov(R(rd), eax);
            CondEnd(site, false);
            return false;
        }
        if ((ins & 0x0E000000u) == 0x0A000000u) { // B / BL
            const uint32_t target = pc + 8u + uint32_t(int32_t((ins & 0x00FFFFFFu) << 8) >> 6);
            Label* site = CondBegin(cond);
            if (ins & (1u << 24)) mov(R(14), pc + 4u);
            Rem();
            ExitDirect(target);
            CondEnd(site, true);
            return cond == 0xEu;
        }
        if ((ins & 0x0F000000u) == 0x0F000000u) { Interp(ins, pc, true); return true; } // SWI
        if ((ins & 0x0F000010u) == 0x0E000010u) { // MRC / MCR
            const uint32_t cp = (ins >> 8) & 15u, crn = (ins >> 16) & 15u, rd = (ins >> 12) & 15u, crm = ins & 15u, op2 = (ins >> 5) & 7u;
            const bool load = (ins >> 20) & 1u;
            if (cp == 14u) {
                if (load && rd != 15u) {
                    Label* site = CondBegin(cond);
                    mov(R(rd), 0);
                    CondEnd(site, false);
                }
                return false;
            }
            if (cp != 15u) { Interp(ins, pc, true); return true; }
            if (load) {
                if (crn == 7u && (crm == 10u || crm == 14u) && op2 == 3u) { // test (and clean): done, Z set
                    Label* site = CondBegin(cond);
                    if (rd == 15u) mov(r13d, 0x4100u); // N=0 Z=1 C=0 V=0
                    else mov(R(rd), 0x40000000u);
                    CondEnd(site, false);
                    return false;
                }
                if (rd != 15u && (crn <= 3u || crn == 5u || crn == 6u || crn == 13u)) {
                    Label* site = CondBegin(cond);
                    auto field = [&](int32_t off) { mov(eax, dword[rbx + off]); mov(R(rd), eax); };
                    if (crn == 0u) {
                        if (op2 == 0u) mov(R(rd), 0x41069265u);
                        else if (op2 == 1u) mov(R(rd), S->cacheType);
                        else mov(R(rd), 0);
                    } else if (crn == 1u) field(kCp15Sctlr);
                    else if (crn == 2u) field(kCp15Ttb);
                    else if (crn == 3u) field(kCp15Dacr);
                    else if (crn == 5u) field(op2 == 1u ? kCp15Ifsr : kCp15Dfsr);
                    else if (crn == 6u) field(kCp15Far);
                    else field(op2 == 1u ? kCp15ContextId : kCp15FcssePid);
                    CondEnd(site, false);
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
            Label* site = CondBegin(cond);
            mov(eax, R(rm));
            imul(eax, R(rs));
            if (acc) add(eax, R(rn));
            mov(R(rd), eax);
            CondEnd(site, false);
            return false;
        }
        if ((ins & 0x0F8000F0u) == 0x00800090u) { // UMULL / UMLAL / SMULL / SMLAL
            const uint32_t hi = (ins >> 16) & 15u, lo = (ins >> 12) & 15u, rs = (ins >> 8) & 15u, rm = ins & 15u;
            const bool sign = (ins >> 22) & 1u, acc = (ins >> 21) & 1u;
            if ((ins & (1u << 20)) || hi == 15u || lo == 15u || rs == 15u || rm == 15u || hi == lo) { Interp(ins, pc, false); return false; }
            Label* site = CondBegin(cond);
            mov(eax, R(rm));
            if (sign) imul(R(rs)); else mul(R(rs)); // edx:eax
            if (acc) { add(eax, R(lo)); adc(edx, R(hi)); }
            mov(R(lo), eax);
            mov(R(hi), edx);
            CondEnd(site, false);
            return false;
        }
        if ((ins & 0x0E000090u) == 0x00000090u && ((ins >> 5) & 3u) != 0) return HalfStore(ins, pc);
        if ((ins & 0x0FBF0FFFu) == 0x010F0000u && ((ins >> 12) & 15u) != 15u) { // MRS rd, CPSR / SPSR
            Label* site = CondBegin(cond);
            const uint32_t rd = (ins >> 12) & 15u;
            Label done;
            if (ins & (1u << 22)) {
                // SPSR; in USR and SYS mode (jitSpsrPtr == &cpsr) the CPSR, with the live flags.
                Label notCpsr;
                mov(rax, qword[rbx + kSpsrPtr]);
                lea(rcx, ptr[rbx + kCpsr]);
                cmp(rax, rcx);
                jne(notCpsr);
                FlagsToArm(edx, ecx);
                mov(eax, Cpsr());
                and_(eax, 0x0FFFFFFFu);
                or_(eax, edx);
                jmp(done);
                L(notCpsr);
                mov(eax, dword[rax]);
            } else {
                FlagsToArm(edx, ecx);                 // everything but the flags is kept in memory
                mov(eax, Cpsr());
                and_(eax, 0x0FFFFFFFu);
                or_(eax, edx);
            }
            L(done);
            mov(R(rd), eax);
            CondEnd(site, false);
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
            Label* site = CondBegin(cond);
            auto loadVal = [&]() { // eax
                if (isImm) mov(eax, Ror32(ins & 0xFFu, ((ins >> 8) & 15u) * 2u));
                else if ((ins & 15u) == 15u) mov(eax, pc + 8u);
                else mov(eax, R(ins & 15u));
            };
            if (mask == 0u) {
                // No fields selected: architectural no-op.
            } else if (useSpsr) {
                Label skip;
                loadVal();
                mov(rcx, qword[rbx + kSpsrPtr]);
                lea(rdx, ptr[rbx + kCpsr]);
                cmp(rcx, rdx);
                je(skip, T_NEAR); // USR/SYS: SetSPSR is a no-op
                if (mask == 0xFFFFFFFFu) {
                    mov(dword[rcx], eax);
                } else {
                    mov(edx, dword[rcx]);
                    and_(edx, ~mask);
                    and_(eax, mask);
                    or_(edx, eax);
                    mov(dword[rcx], edx);
                }
                L(skip);
            } else if (mask == 0xFF000000u) {
                // Flags-only MSR CPSR_f: works identically in every mode (including USR).
                loadVal();
                ArmToFlags(eax, ecx);
                mov(edx, Cpsr());
                and_(edx, 0x00FFFFFFu);
                and_(eax, 0x0F000000u);
                or_(edx, eax);
                mov(Cpsr(), edx);
            } else {
                // Control / mixed MSR CPSR: inline when privileged and the mode and Thumb bits are unchanged.
                Label& msrSlow = NewLabel();
                Label& back = NewLabel();
                loadVal();
                mov(edx, Cpsr());                 // old
                mov(ecx, edx);
                and_(ecx, 0x1Fu);
                cmp(ecx, 0x10u);                  // MODE_USR -> slow path (control fields ignored)
                je(msrSlow, T_NEAR);
                mov(ecx, edx);
                and_(ecx, ~mask);
                and_(eax, mask);
                or_(ecx, eax);                    // new
                if (mask & 0x3Fu) {
                    mov(r8d, ecx);
                    xor_(r8d, edx);
                    test(r8d, 0x3Fu);
                    jnz(msrSlow, T_NEAR);
                }
                mov(Cpsr(), ecx);
                if (mask & 0xC0u) { mov(r9d, ecx); not_(r9d); and_(r9d, edx); and_(r9d, 0xC0u); } // I or F 1 -> 0
                if (mask & 0xF0000000u) ArmToFlags(ecx, edx);
                if (mask & 0xC0u) {
                    // Only call JitAfterIo when I or F went from masked to unmasked.
                    Label& unmask = NewLabel();
                    Label& after = NewLabel();
                    test(r9d, r9d);
                    jnz(unmask, T_NEAR);
                    L(after);
                    slows.push_back({ &unmask, &after, SL_AFTER_IO, 0, pc, ins, false, idx });
                }
                L(back);
                slows.push_back({ &msrSlow, &back, SL_MSR, 0, pc, ins, false, idx });
            }
            CondEnd(site, false);
            return false;
        }
        if ((ins & 0x0C000000u) == 0x00000000u) return DataProc(ins, pc);
        if ((ins & 0x0E000010u) == 0x06000010u) { Interp(ins, pc, true); return true; } // undefined: IOSU syscall
        if ((ins & 0x0C000000u) == 0x04000000u) return LoadStore(ins, pc);
        if ((ins & 0x0E000000u) == 0x08000000u) return BlockXfer(ins, pc);
        Interp(ins, pc, true);
        return true;
    }

    // Thumb-1 shares the ARM ALU and flag rules: equivalent ARM instructions go through DataProc, for the forms
    // it handles entirely in line.
    bool Thumb(uint32_t ins, uint32_t pc) {
        const unsigned top = ins >> 11, d = ins & 7, s = (ins >> 3) & 7;
        const unsigned r = (ins >> 8) & 7, imm = ins & 255;
        constexpr uint32_t immediate = 1u << 25;
        auto alu = [&](unsigned op, unsigned rd, unsigned rn, unsigned operand) {
            return DataProc(0xE0100000u | (op << 21) | (rn << 16) | (rd << 12) | operand, pc);
        };
        if (top < 3) return alu(13, d, 0, s | (top << 5) | (((ins >> 6) & 31) << 7));
        if (top == 3) return alu((ins & 512) ? 2 : 4, d, s, ((ins >> 6) & 7) | ((ins & 1024) ? immediate : 0));
        if (top < 8) {
            constexpr unsigned ops[] = {13, 10, 4, 2};
            return alu(ops[top - 4], r, r, immediate | imm);
        }
        if ((ins & 0xfc00) == 0x4000) {
            const unsigned op = (ins >> 6) & 15;
            if (op == 9) return alu(3, d, s, immediate); // NEG
            if (op == 13) { // MUL rd, rs (sets N, Z; keeps C, V)
                mov(edx, R(d));
                imul(edx, R(s));
                mov(R(d), edx);
                LogicFlags(C_KEEP);
                return false;
            }
            // LSL, LSR, ASR, ROR by register: MOVS rd, rd, <shift> rs
            if (op >= 2 && op <= 4) return alu(13, d, 0, d | 0x10u | ((op - 2) << 5) | (s << 8));
            if (op == 7) return alu(13, d, 0, d | 0x10u | (3u << 5) | (s << 8));
            return alu(op, d, d, s);
        }
        if ((ins & 0xff00) == 0x4700) { // BX / BLX
            const unsigned rs = (ins >> 3) & 15;
            if (rs == 15) mov(eax, pc + 4u); else mov(eax, R(rs));
            if (ins & 0x80) mov(R(14), (pc + 2u) | 1u);
            jmp(S->exitThumbBx, T_NEAR);
            return true;
        }
        if ((ins & 0xfc00) == 0x4400) {
            const unsigned rd = d | ((ins >> 4) & 8), rs = (ins >> 3) & 15;
            const unsigned hop = (ins >> 8) & 3;
            if ((hop == 0 || hop == 2) && (rd == 15) != (rs == 15)) { // ADD / MOV with pc on one side
                if (rd == 15) {
                    if (hop == 0) { mov(eax, pc + 4u); add(eax, R(rs)); } else mov(eax, R(rs));
                    and_(eax, 0xFFFFFFFEu);
                    jmp(S->exitThumb, T_NEAR);
                    return true;
                }
                if (hop == 0) add(R(rd), pc + 4u); else mov(R(rd), pc + 4u);
                return false;
            }
            if (rd != 15 && rs != 15) {
                switch (hop) {
                case 0: mov(eax, R(rs)); add(R(rd), eax); return false;
                case 1: return alu(10, 0, rd, rs);
                case 2: mov(eax, R(rs)); mov(R(rd), eax); return false;
                }
            }
        }
        if (top >= 9 && top <= 19) {
            unsigned rd = d, size = 4;
            bool load = top & 1;
            bool signExt = false;
            if (top == 9 || top >= 18) {
                rd = r;
                if (top == 9) mov(r10d, ((pc + 4u) & ~3u) + imm * 4u);
                else { mov(r10d, R(13)); add(r10d, imm * 4u); }
            } else if (top < 12) {
                const unsigned op = (ins >> 9) & 7;
                if (op == 3) { size = 1; load = true; signExt = true; }      // LDRSB
                else if (op == 7) { size = 2; load = true; signExt = true; } // LDRSH
                else { size = 4u >> (op & 3); load = op >= 4; }
                mov(r10d, R(s));
                add(r10d, R((ins >> 6) & 7));
            } else {
                size = top < 14 ? 4 : top < 16 ? 1 : 2;
                mov(r10d, R(s));
                const uint32_t off = ((ins >> 6) & 31) * size;
                if (off) add(r10d, off);
            }
            // On a miss the interpreter runs the Thumb instruction itself, and the run ends.
            if (load) {
                Load(size, pc);
                if (signExt) { if (size == 1) movsx(eax, al); else movsx(eax, ax); }
                mov(R(rd), eax);
            } else {
                mov(r11d, R(rd));
                Store(size, pc);
            }
            Slow& slow = slows.back();
            slow.kind = SL_INTERP;
            slow.ins = ins;
            slow.end = true;
            return false;
        }
        if (top == 20 || top == 21) {
            if (top == 20) mov(R(r), ((pc + 4u) & ~3u) + imm * 4u);
            else { mov(eax, R(13)); add(eax, imm * 4u); mov(R(r), eax); }
            return false;
        }
        if ((ins & 0xff00) == 0xb000) {
            if (ins & 127) { if (ins & 128) sub(R(13), (ins & 127) * 4u); else add(R(13), (ins & 127) * 4u); }
            return false;
        }
        // PUSH, POP, STMIA and LDMIA are the ARM block transfers with a fixed base and direction.
        {
            uint32_t arm = 0;
            if ((ins & 0xfe00) == 0xb400 && (ins & 0x1ff)) arm = 0xE92D0000u | (ins & 0xffu) | ((ins & 0x100) ? 0x4000u : 0u);
            else if ((ins & 0xfe00) == 0xbc00 && (ins & 0x1ff)) arm = 0xE8BD0000u | (ins & 0xffu) | ((ins & 0x100) ? 0x8000u : 0u);
            else if ((top == 24 || top == 25) && imm && !(top == 24 && (imm & (1u << r)) && (imm & ((1u << r) - 1u)))) arm = (top == 25 ? 0xE8B00000u : 0xE8A00000u) | (r << 16) | imm;
            if (arm) {
                const size_t before = slows.size();
                const bool ends = BlockXfer(arm, pc);
                if (slows.size() > before) { // on a miss the interpreter runs the Thumb instruction itself
                    Slow& slow = slows.back();
                    slow.ins = ins;
                    slow.end = true;
                }
                return ends;
            }
        }
        if (top == 30) { // BL, first half
            blHiPc = pc;
            blHiVal = pc + 4u + (uint32_t(int32_t(ins << 21) >> 21) << 12);
            mov(R(14), blHiVal);
            return false;
        }
        if (top == 31) { // BL, second half (paired in the block, or alone across a page or budget boundary)
            if (idx && blHiPc == pc - 2u) {
                mov(R(14), (pc + 2u) | 1u);
                ExitDirect(blHiVal + ((ins & 0x7ffu) << 1));
            } else {
                mov(eax, R(14));
                add(eax, (ins & 0x7ffu) << 1);
                mov(R(14), (pc + 2u) | 1u);
                test(al, 1);
                jnz(S->exitPc);
                jmp(S->exitThumb, T_NEAR);
            }
            return true;
        }
        if (top == 29) { // BLX, second half: to ARM code
            mov(eax, R(14));
            add(eax, (ins & 0x7ffu) << 1);
            and_(eax, 0xFFFFFFFCu);
            mov(R(14), (pc + 2u) | 1u);
            jmp(S->exitThumbBx, T_NEAR);
            return true;
        }
        if (ins >= 0xd000 && ins < 0xde00) {
            Label* skip = CondBegin((ins >> 8) & 15);
            ExitDirect(pc + 4u + uint32_t(int32_t(int8_t(imm)) * 2));
            L(*skip);
            ExitDirect(pc + 2u);
            return true;
        }
        if (top == 28) {
            ExitDirect(pc + 4u + uint32_t((int(ins & 1023) - int(ins & 1024)) * 2));
            return true;
        }
        // Interworking, SWIs and the rest.
        Interp(ins, pc, true);
        return true;
    }

    const uint8_t* Compile(uint32_t pc, const uint8_t* page, std::vector<uint32_t>& srcOut) {
        blockPc = pc;
        const uint8_t* entry = Here();
        std::vector<Label*> checks;
        Label& budgetExit = NewLabel();
        uint8_t* subSite = nullptr;
        if (thumb) {
            // Keep the exact Thumb instruction budget, including on a mid-block memory miss or a return to the
            // interpreter.
            bool ended = false;
            while (n < kMaxBlock && !ended) {
                const uint32_t cur = pc + 2u * n;
                if (n && !(cur & 4095u)) break;
                const uint8_t* q = page + (cur & 4095u);
                const uint32_t ins = bigEndian ? ((uint32_t(q[0]) << 8) | q[1]) : (uint32_t(q[0]) | (uint32_t(q[1]) << 8));
                srcOut.push_back(ins);
                Label& chk = NewLabel();
                checks.push_back(&chk);
                test(ebp, ebp);
                js(chk, T_NEAR);
                sub(ebp, 1);
                hf = false;
                idx = n++;
                captured = condEnded = false;
                ended = Thumb(ins, cur);
                if (!condEnded) hf = captured;
            }
            if (!ended) { idx = n - 1u; ExitDirect(pc + 2u * n); }
            for (uint32_t i = 0; i < n; ++i) {
                L(*checks[i]);
                mov(eax, pc + 2u * i);
                jmp(S->exitPc, T_NEAR);
            }
        } else {
            test(ebp, ebp);
            js(budgetExit, T_NEAR);
            db(0x81); db(0xED); // sub ebp, imm32 (the block's length)
            subSite = Here();
            dd(0);
            hf = false;
            bool ended = false;
            while (n < kMaxBlock) {
                const uint32_t cur = pc + 4u * n;
                if (n > 0 && ((cur & 0xFFFu) == 0 || (idlePc != 0 && cur == idlePc))) break;
                const uint8_t* q = page + (cur & 0xFFFu);
                const uint32_t ins = bigEndian
                    ? ((uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3])
                    : (uint32_t(q[0]) | (uint32_t(q[1]) << 8) | (uint32_t(q[2]) << 16) | (uint32_t(q[3]) << 24));
                srcOut.push_back(ins);
                idx = n++;
                captured = condEnded = false;
                const bool e = Insn(ins, cur);
                if (!condEnded) hf = captured;
                if (e) { ended = true; break; }
            }
            if (!ended) { idx = n - 1u; ExitDirect(pc + 4u * n); }
            std::memcpy(subSite, &n, 4);
            for (auto& r : rems) { const uint32_t k = n - (r.idx + 1u); std::memcpy(r.at, &k, 4); }
            // out of line
            L(budgetExit);
            mov(eax, pc);
            jmp(S->exitPc, T_NEAR);
        }
        for (auto& st : stubs) {
            PatchRel32(st.field, Here());
            mov(eax, st.target);
            mov(rdx, uint64_t(reinterpret_cast<uintptr_t>(st.field)));
            jmp(S->exitLink, T_NEAR);
        }
        for (auto& sl : slows) {
            idx = sl.idx;
            L(*sl.site);
            switch (sl.kind) {
            case SL_READ:
                mov(eax, sl.pc);
                call(S->thunk[sl.size == 4 ? T_R32 : sl.size == 2 ? T_R16 : T_R8]);
                BailCheck();
                jmp(*sl.back, T_NEAR);
                break;
            case SL_WRITE:
                mov(eax, sl.pc);
                call(S->thunk[sl.size == 4 ? T_W32 : sl.size == 2 ? T_W16 : T_W8]);
                BailCheck();
                jmp(*sl.back, T_NEAR);
                break;
            case SL_AFTER_IO:
                mov(r10d, sl.pc + 4u);
                call(S->thunk[T_AFTER_IO]);
                BailCheck();
                jmp(*sl.back, T_NEAR);
                break;
            case SL_MSR: {
                Label stop;
                mov(r10d, sl.ins);
                mov(r11d, sl.pc);
                call(S->thunk[T_MSR]);
                bt(rax, 32);
                jc(stop, T_NEAR);
                jmp(*sl.back, T_NEAR);
                L(stop);
                if (!thumb && n > sl.idx + 1u) add(ebp, n - (sl.idx + 1u));
                jmp(S->exitCommon, T_NEAR);
                break;
            }
            default:
                mov(r10d, sl.ins);
                mov(r11d, sl.pc);
                call(S->thunk[sl.end ? T_INTERP_END : T_INTERP]);
                if (sl.end) GoOnAfterEnd(sl.idx);
                else { BailCheck(); jmp(*sl.back, T_NEAR); }
                break;
            }
        }
        for (uint32_t i = 0; i < bails.size(); i++) {
            if (!bails[i]) continue;
            L(*bails[i]);
            if (!thumb && n > i + 1u) add(ebp, n - (i + 1u));
            jmp(S->exitCommon, T_NEAR);
        }
        ready();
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

const uint8_t* Lookup(State* S, Arm926& c, uint32_t pc, uint32_t idlePc) {
    // The otherwise unused low address bit separates ARM and Thumb translations at the same address.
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
        // First use of the page since its TLB entry was filled: confirm the page's blocks once, here, and every
        // one of them is good until the next fill.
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
    if (S->cur > S->limit) DoFlush(S, "code cache full");
    auto t0 = std::chrono::steady_clock::now();
    const uint32_t srcOff = uint32_t(S->src.size());
    const uint8_t* code = nullptr;
    uint32_t n = 0;
    try {
        Compiler cc(S, S->cur);
        cc.bigEndian = be;
        cc.thumb = thumb;
        cc.idlePc = idlePc;
        code = cc.Compile(pc, page, S->src);
        n = cc.n;
        S->cur = cc.Here();
    } catch (const std::exception& e) {
        S->src.resize(srcOff);
        if (S->compileFails++ < 8) std::printf("[JIT] %s block at %08x not translated: %s\n", S->name, pc, e.what());
        return nullptr;
    }
    S->blocks[Key(tag, ppage)] = { code, srcOff, n };
    if (code) host::PerfMapBlock(code, size_t(S->cur - code), S->name, pc);
    S->compiled++;
    S->compileTicks += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    {
        State::CodePage& cp = S->pages[ppage];
        const uint32_t off = pc & 0xFFFu, bytes = n * (thumb ? 2u : 4u);
        if (!cp.snap) { cp.snap.reset(new uint8_t[4096]); std::memcpy(cp.snap.get(), page, 4096); }
        else std::memcpy(cp.snap.get() + off, page + off, bytes); // (the rest stays as the other blocks were confirmed)
        cp.blocks.push_back({ off, srcOff, n, thumb });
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
    void* mem = MapCode(codeSize);
    if (!mem) {
        std::printf("[JIT] could not map executable memory for %s; using the interpreter\n", name);
        return nullptr;
    }
    auto st = std::make_unique<State>();
    st->bigEndian = bigEndian;
    st->codeSize = codeSize;
    st->name = name;
    st->cacheType = cacheType;
    st->afterIo = afterIo ? afterIo : &DefaultAfterIo;
    st->base = static_cast<uint8_t*>(mem);
    st->limit = st->base + codeSize - kBlockRoom;
    st->fast = static_cast<FastEntry*>(std::malloc(sizeof(FastEntry) << kFastBits));
    std::memset(st->fast, 0xFF, sizeof(FastEntry) << kFastBits);
    st->stats = debug::Value("jit.stats") != nullptr;
    st->fbHist.assign(256, 0);
    st->fbThumb.assign(256, 0);
    st->endHist.assign(257, 0);
    try {
        Tramp t(st.get());
        t.Emit();
    } catch (const std::exception& e) {
        std::printf("[JIT] %s: trampolines not made (%s); using the interpreter\n", name, e.what());
        return nullptr;
    }
    st->ok = true;
    std::printf("[JIT] %s x86-64 recompiler ready (%zu MiB code cache, %s)\n", name, codeSize >> 20, bigEndian ? "BE" : "LE");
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
    const uint8_t* code = Lookup(S, c, c.r[15], idlePc);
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
    S->idlePc = idlePc;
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
    if (uint8_t* site = c.jitLinkSite) {
        c.jitLinkSite = nullptr;
        const uint32_t target = c.r[15];
        if ((idlePc == 0 || target != idlePc) && site >= S->start && site < S->cur) {
            const uint64_t flushesBefore = S->flushes;
            const uint8_t* tcode = Lookup(S, c, target, idlePc);
            if (tcode && S->flushes == flushesBefore) {
                PatchRel32(site, tcode);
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
    std::printf("[%s-JIT] blocks=%llu code=%.1f MiB flushes=%llu links=%llu lookups=%llu runs=%llu insns=%llu (%.1f per run) compile=%.1f ms interp-calls=%llu step-fallbacks=%llu not-translated=%llu\n",
                S->name, (unsigned long long)S->compiled, double(S->cur - S->base) / (1024.0 * 1024.0),
                (unsigned long long)S->flushes, (unsigned long long)S->links, (unsigned long long)S->lookups,
                (unsigned long long)S->runs, (unsigned long long)S->insns, S->runs ? double(S->insns) / double(S->runs) : 0.0,
                double(S->compileTicks) / 1e6, (unsigned long long)S->interpCalls, (unsigned long long)S->stepFallbacks,
                (unsigned long long)S->compileFails);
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
        // The programs' own code and the RAM below it: a store there (through a loaded address) must not reach
        // the other run, so both start from the same copy and are compared.
        constexpr uint32_t kLowSz = 0x20000u;
        std::vector<uint8_t> leLow(kLowSz), leRefLow(kLowSz);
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
            std::memcpy(leLow.data(), &leBus.ram[0], kLowSz);
            std::memcpy(&leBus.ram[leData], leInit.data(), leDataSz);
            for (uint32_t i = 0; i < 16; i++) leRef.r[i] = regs[i];
            leRef.cpsr = cpsr;
            for (uint32_t i = 0; i < steps; i++) leRef.Step();
            std::memcpy(leRefMem.data(), &leBus.ram[leData], leDataSz);

            std::memcpy(leRefLow.data(), &leBus.ram[0], kLowSz);
            std::memcpy(&leBus.ram[0], leLow.data(), kLowSz);
            std::memcpy(&leBus.ram[leData], leInit.data(), leDataSz);
            for (uint32_t i = 0; i < 16; i++) leDut.r[i] = regs[i];
            leDut.cpsr = cpsr;
            for (uint32_t done = 0; done < steps; ) done += leJit->Run(leDut, steps - done);

            if (leDut.r != leRef.r || leDut.cpsr != leRef.cpsr || std::memcmp(&leBus.ram[leData], leRefMem.data(), leDataSz) != 0 ||
                std::memcmp(&leBus.ram[0], leRefLow.data(), kLowSz) != 0) {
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
